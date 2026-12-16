"""Generate native/Orbit.Tests/parity/cases.json: inputs and the Python app's own results for them,
which the C++ port must reproduce exactly (Orbit.Tests: parity_tests.cpp).

    py -3.14 native/tools/parity/gen_parity.py

The oracle is the Python app itself (pdu_core from the repository root, Python 3.14). Hand-picked edge
cases plus seeded random ones; nothing comes from this PC's own files or installed programs.
Cases where Python raises instead of returning (for example a list as check_plan) are left out: the
C++ port doesn't crash on them, by design.
"""
import json
import math
import os
import random
import struct
import subprocess
import sys
import tempfile

assert sys.version_info[:2] == (3, 14), "use Python 3.14 (the Python app's version)"
HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
sys.path.insert(0, ROOT)
import pdu_core  # noqa: E402

OUT = os.path.join(ROOT, "native", "Orbit.Tests", "parity", "cases.json")
rng = random.Random(20261216)
TMP = tempfile.mkdtemp(prefix="orbit-parity-")
SETTINGS = os.path.join(TMP, "settings.json")
os.environ["DRIVER_UPDATER_SETTINGS"] = SETTINGS

# ---------------------------------------------------------------- random values
ALPHABET = ([chr(c) for c in range(0x20, 0x7F)] + list("äöüßéñçøåœ") + list("日本語中文한국어") +
            ["…", " ", " ", "　", "\t", "\n", "\r", "\x00", "\x1f", "\x7f", "\x85",
             " ", "\U0001F600", "\U0001F680", "\U00010348", "�", "'", '"', "\\"])


def rstr(lo=0, hi=12):
    return "".join(rng.choice(ALPHABET) for _ in range(rng.randint(lo, hi)))


def rnum():
    k = rng.random()
    if k < 0.2:
        return rng.randint(-5, 5)
    if k < 0.35:
        return rng.randint(0, 2000)
    if k < 0.45:
        return rng.choice([0, 1, 0.0, 1.0, -0.0, 0.5, 99.9, 100.4, 1023, 1024, 3999, 4000, -1])
    if k < 0.6:
        return rng.uniform(-1e3, 1e3)
    if k < 0.7:
        return rng.choice([1.7e9, 1.7e9 + 0.25, 4e9, 1e10, 1e17, 9.99e17, 1e18, 2 ** 53 + 1, 2 ** 63 - 1, -2 ** 63])
    if k < 0.8:
        return rng.uniform(1e9, 2e9)
    return rng.randint(-10 ** 12, 10 ** 12)


def rscalar():
    k = rng.random()
    if k < 0.15:
        return None
    if k < 0.3:
        return rng.choice([True, False])
    if k < 0.6:
        return rnum()
    return rstr()


def rvalue(depth=0):
    k = rng.random()
    if depth > 2 or k < 0.6:
        return rscalar()
    if k < 0.8:
        return [rvalue(depth + 1) for _ in range(rng.randint(0, 4))]
    return {rstr(0, 6): rvalue(depth + 1) for _ in range(rng.randint(0, 4))}


def sometimes(gen, p=0.6):
    return gen() if rng.random() < p else rvalue()


def rsettings():
    d = {}
    keys = []

    def add(k, gen):
        if rng.random() < 0.55:
            keys.append((k, gen))
    add("theme", lambda: sometimes(lambda: rng.choice(["dark", "light", "Dark", "system", ""])))
    add("blur", lambda: sometimes(rnum))
    add("sidebar_compact", lambda: sometimes(lambda: rng.choice([True, False, 0, 1])))
    add("shutdown_at", lambda: sometimes(lambda: rng.choice([1.7e9, 1.9e9, 4e9, 1e10, 0, -5, True, 1.7e9 + 0.5])))
    add("shutdown_action", lambda: sometimes(lambda: rng.choice(["shutdown", "restart", "sleep", "hibernate", "off"])))
    add("shutdown_set_at", lambda: sometimes(rnum))

    def rdash():
        res = {}
        for _ in range(rng.randint(0, 5)):
            name = rng.choice(["cleaner", "drivers", "pkg:VC++ Redistributable", "pkg:VC++", "startup", rstr(0, 5)])
            rec = {rng.choice(["at", "err", "found", "size", rstr(1, 4)]): rvalue() for _ in range(rng.randint(0, 5))}
            if rng.random() < 0.5:
                rec["at"] = rng.choice([1.7e9, 4e9, 0, -1, True, "x"])
            res[name] = rec if rng.random() < 0.9 else rvalue()
        d2 = {"res": res if rng.random() < 0.9 else rvalue()}
        if rng.random() < 0.5:
            d2["cleared"] = {rstr(0, 250 if rng.random() < 0.2 else 8): (rstr(0, 700 if rng.random() < 0.2 else 8)
                                                                        if rng.random() < 0.8 else rvalue())
                             for _ in range(rng.choice([0, 3, 70]))}
        for h in ("upd_hist", "free_hist", "health_hist"):
            if rng.random() < 0.6:
                d2[h] = [rng.choice([[rng.choice([1.7e9, 1.71e9, 4e9, 0, True]), rnum()], [1, 2, 3], rvalue()])
                         for _ in range(rng.choice([0, 4, 25]))]
        return d2
    add("dash", lambda: sometimes(rdash, 0.8))
    add("skip", lambda: sometimes(lambda: {rstr(0, 50 if rng.random() < 0.2 else 6):
                                           ({rstr(0, 320 if rng.random() < 0.1 else 8): (rstr(0, 70) if rng.random() < 0.8 else rvalue())
                                             for _ in range(rng.choice([0, 2, 6]))} if rng.random() < 0.85 else rvalue())
                                           for _ in range(rng.choice([0, 2, 25]))}))
    add("check_plan", lambda: rng.choice(["daily9", "daily13", "daily19", "weekly", "monthly", 5, None, True]))
    add("avoid_cpus", lambda: sometimes(lambda: [rng.choice([4, 5, 0, 1023, 1024, -1, True, 4.0, "4", 7])
                                                 for _ in range(rng.choice([0, 3, 70]))]))
    add("alerts", lambda: sometimes(lambda: {k: (rng.choice([True, False, 1, "x"]) if k in ("on", "popup", "tray") else
                                                 rng.choice([rnum(), True, 45, 55, 120, 75.9, -3]))
                                             for k in rng.sample(["on", "popup", "tray", "cpu", "mem", "cpu_temp", "gpu_temp", "x"],
                                                                 rng.randint(0, 8))}))
    add("orb_room", lambda: sometimes(lambda: {rstr(0, 90 if rng.random() < 0.2 else 6):
                                               rng.choice([[1, 2], [0, 3999], [4000, 1], [True, 1], [1.0, 2], [1, 2, 3], "x", [5, -1]])
                                               for _ in range(rng.choice([0, 3, 45]))}))
    add("appearance", lambda: sometimes(lambda: rng.choice(["system", "dark", "light", "auto"])))
    add("driver_backup", lambda: sometimes(lambda: rng.choice([True, False, 1])))
    add("autopilot_updates", lambda: sometimes(lambda: rng.choice([True, False, 0])))
    add("cleanup_section", lambda: rng.choice([0, 1, 2, True, False, 0.0, 1.0, -0.0, "1", None, 1.5]))
    add("autopilot", lambda: sometimes(lambda: rng.choice(["off", "sun", "wed", "daily", rstr(15, 25)])))
    for k in ("junk_drives", "clean_protected", "registry_ignore"):
        add(k, lambda: sometimes(lambda: [rstr(0, 650) if rng.random() < 0.05 else (rstr(0, 10) if rng.random() < 0.8 else rvalue())
                                          for _ in range(rng.choice([0, 3, 10]))]))
    add("ignore", lambda: sometimes(lambda: {rstr(0, 50 if rng.random() < 0.2 else 6):
                                             ({rstr(0, 310 if rng.random() < 0.1 else 8): rng.choice([rstr(), True, 5, 2.5, None, [1], {"a": 1}])
                                               for _ in range(rng.choice([0, 3]))} if rng.random() < 0.85 else rvalue())
                                             for _ in range(rng.choice([0, 3, 25]))}))
    add("profile", lambda: sometimes(lambda: {"name": rng.choice(["Gaming", "Focus", rstr(18, 25), 5]),
                                              "prev": rng.choice([{"plan": "guid", "notif": 1, "game": True, "awake": False, "icons": 0,
                                                                   "other": 1, "plan2": 2.5}, {"notif": 1.5, "plan": None}, "x"])}))
    add(rstr(1, 8), rvalue)   # an unknown key
    rng.shuffle(keys)
    for k, gen in keys:
        d[k] = gen()
    return d


# ---------------------------------------------------------------- oracles
def py_load_settings(raw: bytes):
    with open(SETTINGS, "wb") as fh:
        fh.write(raw)
    return pdu_core.load_settings()


def py_load_history(raw: bytes):
    with open(pdu_core.history_path(), "wb") as fh:
        fh.write(raw)
    return pdu_core.load_history()


def subprocess_text(raw: bytes):
    return raw.decode("utf-8", "replace").replace("\r\n", "\n").replace("\r", "\n")


import time  # noqa: E402
cases = {"now": time.time(), "settings": [], "history": [], "winget": [], "vkey": [], "list2cmdline": [], "decode": [],
         "float_repr": [], "str": [], "dumps": []}


def packed(raw: bytes):
    """The input as text when it is valid UTF-8 (smaller), else as hex."""
    try:
        return {"text": raw.decode("utf-8")}
    except UnicodeDecodeError:
        return {"hex": raw.hex()}


def add_settings(raw: bytes, note=""):
    try:
        exp = py_load_settings(raw)
    except Exception:
        return          # Python raises here: not a case the port has to copy
    cases["settings"].append({"note": note, **packed(raw), "expected": json.dumps(exp)})


# hand-picked settings
for note, raw in [
    ("missing file is defaults", None),
    ("empty file", b""),
    ("not JSON", b"{theme: dark}"),
    ("not an object", b"[1, 2]"),
    ("BOM is skipped (utf-8-sig)", b"\xef\xbb\xbf{\"theme\": \"light\"}"),
    ("two BOMs fail", b"\xef\xbb\xbf\xef\xbb\xbf{\"theme\": \"light\"}"),
    ("invalid UTF-8", b"{\"theme\": \"li\xffght\"}"),
    ("NaN blur", b"{\"blur\": NaN, \"theme\": \"light\"}"),
    ("Infinity", b"{\"blur\": Infinity, \"shutdown_at\": -Infinity}"),
    ("bool blur", b"{\"blur\": true}"),
    ("float blur", b"{\"blur\": 33.9}"),
    ("huge blur", b"{\"blur\": 1e300}"),
    ("huge int blur", b"{\"blur\": 100000000000000000000000000000}"),
    ("negative blur", b"{\"blur\": -7.5}"),
    ("duplicate keys: last wins", b"{\"theme\": \"light\", \"blur\": 3, \"theme\": \"dark\"}"),
    ("cleanup_section true", b"{\"cleanup_section\": true}"),
    ("cleanup_section 1.0", b"{\"cleanup_section\": 1.0}"),
    ("cleanup_section -0.0", b"{\"cleanup_section\": -0.0}"),
    ("autopilot 20 emoji", ("{\"autopilot\": \"" + "\\ud83d\\ude00" * 20 + "\"}").encode()),
    ("autopilot 21 emoji", ("{\"autopilot\": \"" + "\\ud83d\\ude00" * 21 + "\"}").encode()),
    ("shutdown_set_at without shutdown_at", b"{\"shutdown_set_at\": 1700000000.5}"),
    ("shutdown_set_at with shutdown_at", b"{\"shutdown_at\": 1800000000, \"shutdown_set_at\": 1700000000}"),
    ("dash VC++ rename after the new name", b"{\"dash\": {\"res\": {\"pkg:VC++\": {\"found\": 1}, \"x\": {}, \"pkg:VC++ Redistributable\": {\"found\": 2}}}}"),
    ("trailing garbage", b"{\"theme\": \"light\"} x"),
    ("control char in string", b"{\"theme\": \"li\x01ght\"}"),
    ("whitespace around", b" \n\t{\"theme\": \"light\"}\r\n "),
]:
    if raw is None:
        if os.path.exists(SETTINGS):
            os.remove(SETTINGS)
        cases["settings"].append({"note": note, "missing": True, "expected": json.dumps(pdu_core.load_settings())})
    else:
        add_settings(raw, note)
for _ in range(1500):
    d = rsettings()
    add_settings(json.dumps(d, ensure_ascii=rng.random() < 0.5).encode("utf-8"), "random")


# history
def rhistory():
    items = []
    for _ in range(rng.choice([0, 3, 8, 8, 8, 8, 8, 8, 8, 305])):
        h = {}
        if rng.random() < 0.9:
            h["t"] = rng.choice([1.7e9 + rng.random(), 1700000000, True, "x", None, 1.7e9])
        if rng.random() < 0.9:
            h["title"] = rstr(0, 320) if rng.random() < 0.1 else (rstr(0, 12) if rng.random() < 0.9 else rvalue())
        for k in ("detail", "kind", "undo", "undone"):
            if rng.random() < 0.7:
                h[k] = {"detail": lambda: rstr(0, 620) if rng.random() < 0.05 else rng.choice([rstr(), 5, 2.5, None, True, [1, "a"], {"k": "v"}]),
                        "kind": lambda: rng.choice(["clean", "startup", rstr(0, 25), 3, None]),
                        "undo": lambda: rng.choice([{"type": "recycle", "paths": [rstr()]}, None, "x", [1]]),
                        "undone": lambda: rng.choice([True, False, 0, 1, "", "x", None])}[k]()
        items.append(h if rng.random() < 0.95 else rvalue())
    return items


for note, raw in [("empty", b""), ("not a list", b"{}"), ("BOM", b"\xef\xbb\xbf[]"), ("invalid", b"[{]")]:
    cases["history"].append({"note": note, **packed(raw), "expected": json.dumps(py_load_history(raw))})
for _ in range(200):
    raw = json.dumps(rhistory(), ensure_ascii=rng.random() < 0.5).encode("utf-8")
    cases["history"].append({"note": "random", **packed(raw), "expected": json.dumps(py_load_history(raw))})


# winget tables
def rwinget():
    lines = []
    for _ in range(rng.randint(0, 3)):
        lines.append(rng.choice(["", "   - \\ | /", "\r-\r\\\r|", "Found an existing package", rstr(0, 30)]))
    for t in range(rng.choice([1, 1, 2])):
        heads = rng.sample(["Name", "Id", "Version", "Available", "Source", "Nom", "Versión", "Disponible", "名前"],
                           rng.choice([3, 4, 5, 5]))
        widths = [max(len(h) + rng.randint(1, 4), rng.randint(4, 28)) for h in heads]
        header = "".join(h.ljust(w) for h, w in zip(heads, widths)).rstrip()
        lines.append(header)
        lines.append("-" * rng.choice([3, 5, len(header) + rng.randint(-2, 4)]))
        for _ in range(rng.randint(0, 7)):
            cells = []
            for w in widths:
                c = rstr(0, w + rng.choice([0, 0, 0, 3])).replace("\n", " ").replace("\r", " ")
                if rng.random() < 0.1:
                    c = c[: max(0, w - 2)] + "…"
                if rng.random() < 0.1:
                    c = rng.choice(["< ", "> ", "~"]) + c
                cells.append(c.ljust(w)[: w + rng.choice([0, 0, 0, 2])])
            lines.append("".join(cells).rstrip() if rng.random() < 0.8 else "".join(cells))
        if rng.random() < 0.4:
            lines.append(rng.choice(["3 upgrades available.", "", "  ", "The following packages have an upgrade available, but require explicit targeting for upgrade:"]))
    sep = rng.choice(["\n", "\r\n", "\r\n", "\r"])
    return sep.join(lines)


for _ in range(800):
    text = rwinget()
    for mc in (4, 3):
        items, saw = pdu_core.parse_winget_table(text, mc)
        cases["winget"].append({"text": text, "min_cols": mc, "items": items, "saw": saw})
for text in ["", "Name Id Version Available Source\n-----\nGit  Git.Git  2.40  2.41  winget",
             "Name   Id        Version  Available Source\n---------------------------------------\n"
             "Git    Git.Git   2.40.0   2.41.0    winget\nNode…  OpenJS.N… < 18.0  20.0      winget\n2 upgrades available.\n"]:
    for mc in (4, 3):
        items, saw = pdu_core.parse_winget_table(text, mc)
        cases["winget"].append({"text": text, "min_cols": mc, "items": items, "saw": saw})


# vkey
DIGITS = "0123456789" + "٠١٢٣٤٥٦٧٨٩" + "०१२३४५६७८९" + "０１２３４５６７８９"
for v in ["8.0.11-rc.1", "", "1", "10.0.19041.1", "v2.3", "a-1.2", "1.2.3.4.5.6", "007.0010", "1" * 30 + ".2",
          "٣.١٤", "2024-01-02", "1..2", "-5", "１０.２"]:
    cases["vkey"].append({"v": v, "n": 4, "expected": [str(x) for x in pdu_core.vkey(v)]})
for _ in range(1500):
    v = "".join(rng.choice(DIGITS + ".-abc ~_") for _ in range(rng.randint(0, 25)))
    n = rng.choice([1, 2, 3, 4, 4, 4, 6])
    cases["vkey"].append({"v": v, "n": n, "expected": [str(x) for x in pdu_core.vkey(v, n)]})

# list2cmdline
for _ in range(800):
    args = ["".join(rng.choice(['a', 'b', ' ', '\t', '"', '\\', 'ä', '日', "'"]) for _ in range(rng.randint(0, 8)))
            for _ in range(rng.randint(0, 5))]
    cases["list2cmdline"].append({"args": args, "expected": subprocess.list2cmdline(args)})

# decode (subprocess text mode)
for raw in [b"", b"\xff", b"\xe0\x80", b"\xe0\xa0", b"\xf0\x90\x80", b"\xf0\x90\x80A", b"\xed\xa0\x80", b"\xc0\xaf",
            b"\xf4\x90\x80\x80", b"a\r\nb\rc\n\r", "日本\U0001F600".encode(), b"\xef\xbb\xbfx"]:
    cases["decode"].append({"bytes": raw.hex(), "expected": subprocess_text(raw)})
for _ in range(3000):
    raw = bytes(rng.choice([rng.randrange(256), rng.choice(b"\r\n"), rng.randrange(0x80, 0xC0), rng.randrange(0xC0, 0x100)])
                for _ in range(rng.randint(0, 12)))
    cases["decode"].append({"bytes": raw.hex(), "expected": subprocess_text(raw)})

# float repr (as Python's float.hex so the exact double is passed)
specials = [0.0, -0.0, 1.0, 0.1, 1e16, 1e15, 9999999999999998.0, 1e-4, 1e-5, 0.00012345, 123456789.123, 1.7e9,
            5e-324, 1.7976931348623157e308, 2.5, 1e22, 1e-7, 100.0, 1234.5e10, float("inf"), float("-inf")]
for x in specials:
    cases["float_repr"].append({"hex": float.hex(x), "expected": repr(x)})
for _ in range(3000):
    k = rng.random()
    if k < 0.5:
        x = struct.unpack("<d", struct.pack("<Q", rng.getrandbits(64)))[0]
        if math.isnan(x):
            continue
    elif k < 0.8:
        x = rng.uniform(-1e6, 1e6)
    else:
        x = float(rng.randint(-10 ** 17, 10 ** 17)) / rng.choice([1, 10, 1000, 7])
    cases["float_repr"].append({"hex": float.hex(x), "expected": repr(x)})

# str() and json.dumps of loaded values
for _ in range(1500):
    v = rvalue()
    text = json.dumps(v, ensure_ascii=False)
    loaded = json.loads(text)
    cases["str"].append({"json": text, "expected": str(loaded)})
    cases["dumps"].append({"json": text, "expected": json.dumps(loaded)})

os.makedirs(os.path.dirname(OUT), exist_ok=True)
with open(OUT, "w", encoding="utf-8", newline="\n") as fh:
    json.dump(cases, fh, ensure_ascii=False, separators=(",", ":"))
print({k: len(v) for k, v in cases.items() if isinstance(v, list)}, "->", os.path.relpath(OUT, ROOT), os.path.getsize(OUT) // 1024, "KB")
