"""Parity of the health and alert rules: made-up cases through driver_updater.py and through the
C++ port (Orbit.Tests --status-parity). Nothing on the PC is read or changed except the drives'
free space (read-only, for the Orbit view's section health).
Usage: py -3.14 native/tools/parity/check_status_rules.py [Debug|Release]
"""
import json, os, random, subprocess, sys, tempfile, types

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
sys.path.insert(0, ROOT)
os.environ["DRIVER_UPDATER_SETTINGS"] = os.path.join(tempfile.mkdtemp(), "settings.json")
import driver_updater as du  # noqa: E402

du.save_settings = lambda *a, **k: None
cfg = sys.argv[1] if len(sys.argv) > 1 else "Debug"
exe = os.path.join(ROOT, "native", "bin", "x64", cfg, "Orbit.Tests", "Orbit.Tests.exe")
rnd = random.Random(9)
NOW = 1_790_000_000.0
real_time = du.time
clock = [NOW]
du.time = types.SimpleNamespace(**{k: getattr(real_time, k) for k in dir(real_time) if not k.startswith("_")})
du.time.time = lambda: clock[0]

KEYS = ["drivers", "pkg:Programs", "pkg:Python", "pkg:.NET", "pkg:VC++", "pkg:Node.js", "startup", "cleaner", "crashes", "junk"]


def rand_res():
    res = {}
    for k in rnd.sample(KEYS, rnd.randint(0, len(KEYS))):
        r = {"at": NOW - rnd.choice([0, 3600, 5 * 86400, 8 * 86400, 20 * 86400, 40 * 86400, 100 * 86400])}
        if rnd.random() < 0.2:
            r["err"] = rnd.random() < 0.5
        if k.startswith("pkg:") or k == "drivers":
            r["updates"] = rnd.choice([0, 1, 2, 3, 5, 9, 14])
            r["items"] = rnd.randint(0, 80)
        elif k == "startup":
            r.update(apps=rnd.randint(0, 40), enabled=rnd.randint(0, 30))
            if rnd.random() < 0.5:
                r["unverified"] = rnd.randint(0, 5)
        elif k in ("cleaner", "junk"):
            r["bytes"] = rnd.choice([0, 512 << 20, 1 << 30, 3 << 30, 5 << 30, 9 << 30, 20 << 30])
        elif k == "crashes":
            r["score"] = rnd.randint(10, 100)
            if rnd.random() < 0.5:
                r["verdict"] = rnd.choice(["Stable", "Some crashes", "Unstable"])
        res[k] = r
    return res


def rand_drives():
    out = []
    for L in rnd.sample("CDEFGH", rnd.randint(0, 4)):
        total = rnd.choice([4 << 30, 64 << 30, 500 << 30, 2000 << 30])
        pct = rnd.choice([10.0, 50.0, 85.0, 90.0, 92.5, 95.0, 99.0])
        free = int(total * (100 - pct) / 100)
        out.append({"letter": L + ":", "total": total, "free": free, "used": total - free, "pct": 100.0 * (total - free) / total,
                    "removable": rnd.random() < 0.2})
    return out


cases, expect = [], []
# health_score
for _ in range(400):
    res, drives, alerts = rand_res(), rand_drives(), rnd.choice([0, 0, 1, 2, 4])
    cases.append({"fn": "health", "res": res, "drives": drives, "alerts": alerts, "now": NOW})
    sc, lost = du.health_score(res, drives, alerts, NOW)
    expect.append([sc, [list(x) for x in lost], du.health_word(sc)])
# StatusPage._health
for _ in range(300):
    o = {"cpu_avg": rnd.choice([0, 30, 60, 61, 85, 86, 99.5]), "mem": rnd.choice([None, 50, 70.5, 80, 81, 91]),
         "drive": rnd.choice([None, 50, 80.5, 90, 91, 96]), "cpu_temp": rnd.choice([None, 50, 80, 81, 90, 91]),
         "gpu_temp": rnd.choice([None, 60, 85, 86])}
    cases.append({"fn": "live", **o})
    ns = types.SimpleNamespace(cpu_avg=o["cpu_avg"], mem={"pct": o["mem"]} if o["mem"] is not None else None,
                               drive={"pct": o["drive"]} if o["drive"] is not None else None,
                               sensors={"cpu_temp": o["cpu_temp"], "gpus": [{"temp": o["gpu_temp"]}]})
    expect.append(list(du.StatusPage._health(ns)))
# App._compute_health (this PC's real drives, read-only)
sysdrive = os.environ.get("SystemDrive", "C:").upper()
for _ in range(200):
    res = rand_res()
    cases.append({"fn": "section", "res": res, "sys": sysdrive, "now": NOW})
    h = du.App._compute_health(types.SimpleNamespace(), res)
    expect.append({k: {"h": v[0], "line": v[1]} for k, v in h.items()})
# dash_record / _dash_hist_push
for _ in range(150):
    settings = {"dash": {"res": rand_res()}} if rnd.random() < 0.5 else {}
    steps, t = [], NOW
    fake = types.SimpleNamespace(settings=json.loads(json.dumps(settings)), dashboard=None)
    fake._dash_hist_push = lambda f=fake: du.App._dash_hist_push(f)
    for _ in range(rnd.randint(1, 20)):
        t += rnd.choice([1, 60, 3 * 3600, 7 * 3600])
        key = rnd.choice(KEYS)
        data = {"updates": rnd.choice([0, 1, 2, 5]), "items": rnd.randint(0, 9), "err": rnd.random() < 0.1}
        push = rnd.random() < 0.8
        steps.append([key, data, t, push])
        clock[0] = t
        fake.dashboard = types.SimpleNamespace(_step_i=-1 if push else 0, refresh=lambda: None)
        du.App._dash_record(fake, key, dict(data))
    cases.append({"fn": "dash", "settings": settings, "steps": steps})
    expect.append(fake.settings["dash"])
# AlertWatcher
popups = []
du.windows_popup = lambda title, text, *a, **k: popups.append([title, text])
for _ in range(150):
    st = {"alerts": {k: v for k, v in {"on": rnd.random() < 0.9, "popup": rnd.random() < 0.8, "cpu": rnd.choice([60, 90]),
                                        "mem": rnd.choice([50, 90]), "cpu_temp": rnd.choice([60, 90]),
                                        "gpu_temp": rnd.choice([70, 87])}.items() if rnd.random() < 0.7}}
    app = types.SimpleNamespace(settings=st, log=lambda *a: None, dashboard=None)
    w = du.AlertWatcher(app, start=False)
    w._read_sensors = lambda now: None
    steps, looks, t = [], [], NOW
    for _ in range(rnd.randint(1, 120)):
        t += rnd.choice([5, 5, 5, 60, 400, 4000])
        cpu, mem = rnd.choice([10.0, 55.0, 85.0, 95.0, 100.0]), rnd.choice([30.0, 45.0, 85.0, 92.0])
        drives = rand_drives() if rnd.random() < 0.3 else []
        sensors = {"cpu_temp": rnd.choice([None, 40, 85, 95]),
                   "gpus": [{"name": rnd.choice(["RTX", None, ""]), "temp": rnd.choice([None, 50, 80, 90])} for _ in range(rnd.randint(0, 2))]}
        steps.append([t, cpu, mem, drives, sensors])
        clock[0] = t
        w.sensors = sensors
        before = set(w.active)
        popups.clear()
        w.check(t, cpu=cpu, mem=mem, drives=drives)
        looks.append([set(w.active) != before, {k: w.active[k] for k in sorted(w.active)}, list(popups)])
    cases.append({"fn": "alerts", "settings": st, "steps": steps})
    expect.append(looks)

fd, path = tempfile.mkstemp(suffix=".json")
with os.fdopen(fd, "w", encoding="utf-8") as f:
    json.dump(cases, f)
got = json.loads(subprocess.run([exe, "--status-parity", path], capture_output=True, text=True, encoding="utf-8").stdout)
os.unlink(path)
expect = json.loads(json.dumps(expect))
bad = 0
by = {}
for c, e, g in zip(cases, expect, got):
    by.setdefault(c["fn"], [0, 0])
    by[c["fn"]][0] += 1
    if e != g:
        by[c["fn"]][1] += 1
        bad += 1
        if bad <= 5:
            print("DIFF", c["fn"], "\n  python:", json.dumps(e)[:900], "\n  c++:   ", json.dumps(g)[:900])
al = [l for c, e in zip(cases, expect) if c["fn"] == "alerts" for l in e]
print(f"alert looks: {len(al)}, with alerts on {sum(1 for l in al if l[1])}, popups {sum(len(l[2]) for l in al)}, "
      f"keys {sorted({k.rstrip('0123456789') for l in al for k in l[1]})}")
for fn, (n, d) in by.items():
    print(f"{fn:8} {n} cases, {d} differ")
print("ALL IDENTICAL" if not bad and len(got) == len(cases) else f"{bad} differ ({len(got)} of {len(cases)} answered)")
