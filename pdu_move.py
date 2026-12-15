"""Move to a New PC: your apps and Orbit's settings in one file, and back on the new PC.

    export_bundle(path)       writes the .orbit file: every installed program (with its winget id
                              when winget knows it), and Orbit's own settings
    read_bundle(path)         reads one back
    plan(bundle)              compares it with this PC: what can be installed with winget, what is
                              already here, what has to be downloaded by hand
    install(pkg_id, source)   installs one app with winget, quietly

The file holds program names, versions, publishers and winget ids, and Orbit's settings; no
passwords, no personal files. It is only written where you choose to save it.
"""
import json
import os
import platform
import re
import time

import pdu_core as C

FORMAT = "orbit-move"
SKIP_SETTINGS = ("profile", "orb_room", "autopilot", "window", "geometry", "sidebar_compact", "avoid_cpus", "blur")   # (this PC's own)


def _winget_list():
    """[{name, id, version, source}] of what winget sees installed ([] without winget)."""
    if not C.winget_available():
        return []
    rc, out, _err = C.run_cmd(["winget", "list", "--accept-source-agreements", "--disable-interactivity"],
                              timeout=300)
    items, _saw = C.parse_winget_table(out, min_cols=3)
    return [{"name": i["name"], "id": i["id"], "version": i["installed"], "source": i["source"]}
            for i in items if i.get("source") in ("winget", "msstore") and not i.get("truncated")]


def _norm(name):
    return re.sub(r"[^a-z0-9]+", "", re.sub(r"\(.*?\)|\bx64\b|\bx86\b|\b\d+(\.\d+)+\b", "", (name or "").lower()))


def export_bundle(path, log=None):
    note = log or (lambda *_a: None)
    note("Reading the apps winget knows")
    wg = _winget_list()
    note("Reading every installed program")
    progs = C.read_installed_programs()
    by_name = {_norm(w["name"]): w for w in wg}
    apps, seen = [], set()
    for w in wg:
        apps.append({"name": w["name"], "version": w["version"], "publisher": "", "id": w["id"],
                     "source": w["source"]})
        seen.add(_norm(w["name"]))
    for p in progs:
        n = _norm(p["name"])
        if not n or n in seen:
            continue
        seen.add(n)
        w = by_name.get(n)
        apps.append({"name": p["name"], "version": p.get("version", ""), "publisher": p.get("publisher", ""),
                     "id": w["id"] if w else "", "source": w["source"] if w else "", "site": p.get("site", "")})
    apps.sort(key=lambda a: a["name"].lower())
    note("Adding Orbit's settings")
    settings = {k: v for k, v in (C.load_settings() or {}).items() if k not in SKIP_SETTINGS}
    bundle = {"format": FORMAT, "version": 1, "made": time.time(), "from": platform.node(),
              "windows": platform.version(), "orbit": C.APP_VERSION, "apps": apps, "settings": settings}
    tmp = path + ".tmp"
    with open(tmp, "w", encoding="utf-8") as fh:
        json.dump(bundle, fh, indent=1)
    os.replace(tmp, path)
    return bundle


def read_bundle(path):
    with open(path, encoding="utf-8") as fh:
        b = json.load(fh)
    if not isinstance(b, dict) or b.get("format") != FORMAT or not isinstance(b.get("apps"), list):
        raise ValueError("That isn't an Orbit move file.")
    return b


def plan(bundle, log=None):
    """The bundle's apps, each with state: 'here' (already installed), 'install' (winget can
    install it), 'manual' (download it yourself). Newest name first by state."""
    note = log or (lambda *_a: None)
    note("Reading this PC's apps")
    here_ids = {w["id"].lower() for w in _winget_list()}
    here_names = {_norm(p["name"]) for p in C.read_installed_programs()}
    out = []
    for a in bundle.get("apps") or []:
        if not isinstance(a, dict) or not a.get("name"):
            continue
        if (a.get("id") and a["id"].lower() in here_ids) or _norm(a["name"]) in here_names:
            state = "here"
        elif a.get("id"):
            state = "install"
        else:
            state = "manual"
        out.append(dict(a, state=state))
    return out


def install(pkg_id, source="winget", log=None):
    """Install one app with winget, quietly. Returns (ok, message)."""
    args = ["winget", "install", "--id", pkg_id, "--exact", "--silent", "--accept-package-agreements",
            "--accept-source-agreements", "--disable-interactivity"]
    if source in ("winget", "msstore"):
        args += ["--source", source]
    lines = []
    rc = C.stream_command(args, log or (lambda *_a: None), lines=lines)
    code = C.u32(rc)
    if code == 0 or code in C.WINGET_RESTART_CODES:
        return True, "Installed" + (" (restart to finish)" if code in C.WINGET_RESTART_CODES else "")
    if code == 0x8A15002B or any("already installed" in ln.lower() for ln in lines):
        return True, "Already installed"
    why = C.WINGET_REASONS.get(code) if hasattr(C, "WINGET_REASONS") else None
    return False, why or (lines[-1].strip() if lines else f"winget code {code:#010x}")


def apply_settings(bundle, current):
    """The bundle's Orbit settings laid over the current ones (machine-specific ones kept)."""
    new = dict(current or {})
    for k, v in (bundle.get("settings") or {}).items():
        if k not in SKIP_SETTINGS:
            new[k] = v
    return new
