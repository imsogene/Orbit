"""Orbit 2.0 Insights: what Windows already records about the PC, read and explained.

    scan_crashes(days)   blue screens, unexpected restarts, hardware (WHEA) errors, app crashes
    scan_boot()          how long each boot took and what slowed it (Diagnostics-Performance)
    scan_privacy()       which apps used the camera, microphone, location and screen capture
    scan_health()        drive wear and temperature, battery wear

Everything is read from the PC itself (event logs, the registry, Windows' own reports); nothing
is sent anywhere. Each scan returns plain dicts the app turns into rows. A source that needs
administrator rights (the boot log, drive counters) reports that instead of failing.

    python pdu_insights.py crashes|boot|privacy|health     prints what it found (for testing)
"""
import datetime as _dt
import json
import os
import re
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET

try:
    import winreg
except ImportError:                       # (not Windows: the scans report nothing)
    winreg = None

CREATE_NO_WINDOW = 0x08000000


class NeedsAdmin(Exception):
    pass


def is_admin():
    try:
        import ctypes
        return bool(ctypes.windll.shell32.IsUserAnAdmin())
    except Exception:
        return False


def _ps(script, timeout=90):
    """Run a PowerShell script and return its JSON output (None when it printed nothing)."""
    proc = subprocess.run(
        ["powershell", "-NoProfile", "-NonInteractive", "-Command",
         "[Console]::OutputEncoding=[Text.Encoding]::UTF8; " + script],
        capture_output=True, text=True, encoding="utf-8", errors="replace",
        creationflags=CREATE_NO_WINDOW, timeout=timeout)
    out = (proc.stdout or "").strip()
    err = (proc.stderr or "").strip()
    if "unauthorized operation" in err.lower() or "access is denied" in err.lower() \
            or "not available to the client" in err.lower():
        raise NeedsAdmin(err.splitlines()[0] if err else "administrator rights needed")
    if not out:
        return None
    try:
        return json.loads(out)
    except ValueError:
        return None


def _list(v):
    if v is None:
        return []
    return v if isinstance(v, list) else [v]


def _when(iso):
    """'2026-12-08T01:02:24.000Z' -> local datetime (None if it doesn't parse)."""
    try:
        t = _dt.datetime.fromisoformat(str(iso).replace("Z", "+00:00"))
        return t.astimezone().replace(tzinfo=None)
    except (ValueError, TypeError):
        return None


def ago(t, now=None):
    """'2 hours ago', 'yesterday', '3 days ago' for a local datetime."""
    if t is None:
        return ""
    now = now or _dt.datetime.now()
    s = (now - t).total_seconds()
    if s < 90:
        return "just now"
    if s < 3600:
        return f"{int(s // 60)} minutes ago"
    if s < 86400:
        h = int(s // 3600)
        return "1 hour ago" if h == 1 else f"{h} hours ago"
    d = (now.date() - t.date()).days
    if d <= 1:
        return "yesterday"
    if d < 45:
        return f"{d} days ago"
    if d < 700:
        return "1 month ago" if d // 30 == 1 else f"{d // 30} months ago"
    return f"{d // 365} years ago"


# The events a scan reads: each event's named data (EventData/UserData) and its plain values.
_EVENTS_PS = r"""
$f = @{LogName='%LOG%'; StartTime=(Get-Date).AddDays(-%DAYS%)}
%FILTER%
$ev = Get-WinEvent -FilterHashtable $f -MaxEvents %MAX% -ErrorAction SilentlyContinue -ErrorVariable gerr
foreach ($e in $gerr) { if ($e.Exception -and $e.Exception.Message -match 'unauthorized') { [Console]::Error.WriteLine('unauthorized operation'); exit } }
$out = foreach ($e in $ev) {
  $x = [xml]$e.ToXml(); $d = @{}; $v = @()
  $nodes = @()
  if ($x.Event.EventData) { $nodes += $x.Event.EventData.ChildNodes }
  if ($x.Event.UserData) { foreach ($c in $x.Event.UserData.ChildNodes) { $nodes += $c.ChildNodes } }
  foreach ($n in $nodes) {
    $t = $n.InnerText
    if ($n.Attributes -and $n.Attributes['Name']) { $d[$n.Attributes['Name'].Value] = $t } elseif ($n.LocalName -ne 'Data' -and $n.LocalName -ne 'Binary') { $d[$n.LocalName] = $t }
    $v += $t
  }
  $m = $null; try { $m = $e.Message } catch {}
  if ($m -and $m.Length -gt 600) { $m = $m.Substring(0, 600) }
  [pscustomobject]@{id=$e.Id; p=$e.ProviderName; t=$e.TimeCreated.ToUniversalTime().ToString('o'); d=$d; v=$v; m=$m}
}
ConvertTo-Json -InputObject @($out) -Depth 4 -Compress
"""


def read_events(log, days=90, ids=None, provider=None, max_events=400, timeout=120):
    flt = []
    if ids:
        flt.append("$f['Id'] = @(" + ",".join(str(int(i)) for i in ids) + ")")
    if provider:
        flt.append("$f['ProviderName'] = '" + provider.replace("'", "''") + "'")
    script = (_EVENTS_PS.replace("%LOG%", log.replace("'", "''")).replace("%DAYS%", str(int(days)))
              .replace("%FILTER%", "\n".join(flt)).replace("%MAX%", str(int(max_events))))
    out = []
    for e in _list(_ps(script, timeout=timeout)):
        if isinstance(e, dict):
            e["when"] = _when(e.get("t"))
            e["d"] = e.get("d") or {}
            e["v"] = [str(x) for x in _list(e.get("v")) if x is not None]
            out.append(e)
    return out


# ---- Crash Detective --------------------------------------------------------------------------
BUGCHECKS = {   # stop code: (its name, what it usually means)
    0x0A: ("IRQL_NOT_LESS_OR_EQUAL", "A driver touched memory it shouldn't have. Usually a faulty or outdated driver."),
    0x1A: ("MEMORY_MANAGEMENT", "Windows found memory in a broken state. Often faulty RAM or an unstable memory overclock (XMP/EXPO)."),
    0x1E: ("KMODE_EXCEPTION_NOT_HANDLED", "A driver hit an error it couldn't handle."),
    0x3B: ("SYSTEM_SERVICE_EXCEPTION", "A driver or system service crashed. Graphics and antivirus drivers are common causes."),
    0x50: ("PAGE_FAULT_IN_NONPAGED_AREA", "Something read memory that wasn't there. A driver bug or faulty RAM."),
    0x7E: ("SYSTEM_THREAD_EXCEPTION_NOT_HANDLED", "A system thread crashed, usually inside a driver."),
    0x7F: ("UNEXPECTED_KERNEL_MODE_TRAP", "The CPU raised an error Windows couldn't recover from. Often hardware or overclocking."),
    0x9F: ("DRIVER_POWER_STATE_FAILURE", "A driver didn't answer while the PC went to sleep or woke up."),
    0xA: ("IRQL_NOT_LESS_OR_EQUAL", "A driver touched memory it shouldn't have."),
    0xC2: ("BAD_POOL_CALLER", "A driver misused Windows' memory pool."),
    0xD1: ("DRIVER_IRQL_NOT_LESS_OR_EQUAL", "A driver touched memory it shouldn't have. Network, storage and graphics drivers are common causes."),
    0xEF: ("CRITICAL_PROCESS_DIED", "A process Windows can't live without stopped. Can be disk errors or damaged system files."),
    0x101: ("CLOCK_WATCHDOG_TIMEOUT", "A CPU core stopped responding. Very often an unstable CPU, overclock or BIOS."),
    0x113: ("VIDEO_DXGKRNL_FATAL_ERROR", "The graphics system failed. Usually the graphics driver."),
    0x116: ("VIDEO_TDR_FAILURE", "The graphics card stopped responding and couldn't be reset. Usually the graphics driver, sometimes heat or power."),
    0x117: ("VIDEO_TDR_TIMEOUT_DETECTED", "The graphics card stopped responding for a moment."),
    0x119: ("VIDEO_SCHEDULER_INTERNAL_ERROR", "The graphics scheduler failed. Usually the graphics driver."),
    0x124: ("WHEA_UNCORRECTABLE_ERROR", "The hardware itself reported a fatal error: CPU, memory or motherboard. Check overclocks, BIOS and temperatures."),
    0x133: ("DPC_WATCHDOG_VIOLATION", "A driver took too long. Storage (SSD) and network drivers are common causes."),
    0x139: ("KERNEL_SECURITY_CHECK_FAILURE", "Windows found damaged data in the kernel. A driver bug or faulty RAM."),
    0x13A: ("KERNEL_MODE_HEAP_CORRUPTION", "A driver damaged kernel memory."),
    0x154: ("UNEXPECTED_STORE_EXCEPTION", "Windows' memory store failed. Often the system drive."),
    0xFC: ("ATTEMPTED_EXECUTE_OF_NOEXECUTE_MEMORY", "Code ran from memory that holds only data. A driver bug, faulty RAM or an unstable CPU."),
    0x1D8: ("ATTEMPTED_SWITCH_FROM_DPC", "A driver did something not allowed at that moment."),
}


def bugcheck_text(code):
    name, why = BUGCHECKS.get(code, ("", ""))
    if not name:
        return f"Stop code 0x{code:X}", "Windows stopped to protect itself. Check for driver and BIOS updates."
    return name, why


def _int(s, default: "int | None" = 0):
    try:
        s = str(s).strip()
        return int(s, 16) if s.lower().startswith("0x") else int(s)
    except (ValueError, TypeError):
        return default


def _apic(e):
    for k, v in e["d"].items():
        if "apic" in k.lower():
            return _int(v, None)
    m = re.search(r"APIC ID:\s*(\d+)", e.get("m") or "")
    return int(m.group(1)) if m else None


def _whea_component(e):
    m = re.search(r"Component:\s*([^\r\n]+)", e.get("m") or "")
    if m:
        return m.group(1).strip()
    src = (e["d"].get("ErrorSource") or "")
    return {"1": "Processor", "2": "Processor", "3": "PCI Express", "4": "PCI Express"}.get(src, "Hardware")


def scan_crashes(days=90, log=None):
    """Crashes over the last `days`: [finding] newest first, plus a summary dict.
    finding: {kind, severity ('high'|'medium'|'low'), title, sub, why, advice, when, count, key}"""
    note = log or (lambda *_a: None)
    found = []
    note("Reading blue screens and unexpected restarts")
    sys_ev = read_events("System", days, ids=(41, 1001, 6008))
    note("Reading hardware errors")
    whea = read_events("System", days, provider="Microsoft-Windows-WHEA-Logger")
    note("Reading app crashes")
    app_ev = read_events("Application", days, ids=(1000, 1002), max_events=600)

    # blue screens: BugCheck 1001 (from WER) carries the stop code and dump; Kernel-Power 41 also has it
    seen_bsod = set()
    for e in sys_ev:
        if e["id"] == 1001 and "BugCheck" in (e.get("p") or "") + " " + " ".join(e["v"][:1]) \
                or (e["id"] == 1001 and "SystemErrorReporting" in (e.get("p") or "")):
            first = (e["d"].get("param1") or (e["v"][0] if e["v"] else "") or "")
            m = re.search(r"0x[0-9a-fA-F]+", first)
            code = _int(m.group(0)) if m else 0
            dump = e["d"].get("param2") or (e["v"][1] if len(e["v"]) > 1 else "")
            name, why = bugcheck_text(code)
            key = (e["when"].replace(second=0, microsecond=0) if e["when"] else None)
            seen_bsod.add(key)
            found.append({"kind": "bsod", "severity": "high", "code": code, "dump": dump,
                          "title": f"Blue screen: {name}", "why": why, "when": e["when"],
                          "advice": _bsod_advice(code), "count": 1, "key": f"bsod:{code:X}"})
    for e in sys_ev:
        if e["id"] == 41:
            code = _int(e["d"].get("BugcheckCode"), 0)
            near = any(k and e["when"] and abs((e["when"] - k).total_seconds()) < 600 for k in seen_bsod)
            if code and near:
                continue                           # the same blue screen, already listed
            if code:
                name, why = bugcheck_text(code)
                found.append({"kind": "bsod", "severity": "high", "code": code, "dump": "",
                              "title": f"Blue screen: {name}", "why": why, "when": e["when"],
                              "advice": _bsod_advice(code), "count": 1, "key": f"bsod:{code:X}"})
            else:
                btn = _int(e["d"].get("PowerButtonTimestamp"), 0)
                if btn:
                    why = "The power button was held down to turn the PC off."
                    adv = "If the PC had frozen first, look at the other entries around this time."
                else:
                    why = ("The PC turned off or restarted without shutting down: a freeze, a power cut, "
                           "or a hardware fault that left no blue screen.")
                    adv = ("If this keeps happening, check temperatures, the power supply and any CPU or "
                           "memory overclock.")
                found.append({"kind": "restart", "severity": "medium", "title": "Unexpected restart",
                              "why": why, "advice": adv, "when": e["when"], "count": 1, "key": "restart"})

    # hardware errors, grouped by component and CPU
    groups = {}
    for e in whea:
        fatal = e["id"] in (1, 18, 20, 46)
        comp = _whea_component(e)
        apic = _apic(e)
        k = (comp, apic, fatal)
        g = groups.setdefault(k, {"n": 0, "last": None, "first": None})
        g["n"] += 1
        if e["when"] and (g["last"] is None or e["when"] > g["last"]):
            g["last"] = e["when"]
        if e["when"] and (g["first"] is None or e["when"] < g["first"]):
            g["first"] = e["when"]
    for (comp, apic, fatal), g in groups.items():
        where = comp
        if apic is not None and "proc" in comp.lower():
            where = f"CPU core (APIC ID {apic})"
        found.append({
            "kind": "whea", "severity": "high" if fatal or g["n"] >= 5 else "medium",
            "title": f"{where} reported {'a fatal' if fatal else 'corrected'} hardware error"
                     + ("s" if g["n"] > 1 and not fatal else ""),
            "why": ("The hardware caught its own mistake and fixed it this time. Repeated errors from one "
                    "core usually mean it's unstable." if not fatal else
                    "The hardware hit an error it couldn't fix, which stops Windows."),
            "advice": ("Remove any CPU or memory overclock, update the BIOS, and check temperatures. If one "
                       "core keeps reporting errors, the CPU may need replacing under warranty."
                       if "proc" in comp.lower() or "CPU" in where else
                       "Update the BIOS and the driver for this device, and reseat it if you can."),
            "when": g["last"], "first": g["first"], "count": g["n"], "apic": apic,
            "key": f"whea:{comp}:{apic}:{fatal}"})

    # app crashes and hangs, grouped by program (and the module that failed)
    apps = {}
    for e in app_ev:
        if (e.get("p") or "") not in ("Application Error", "Application Hang"):
            continue                               # (other programs log their own events with these ids)
        d, v = e["d"], e["v"]
        app = d.get("AppName") or d.get("Application") or (v[0] if v else "")
        if not app:
            continue
        module = d.get("ModuleName") or (v[3] if e["id"] == 1000 and len(v) > 3 else "")
        exc = d.get("ExceptionCode") or (v[6] if e["id"] == 1000 and len(v) > 6 else "")
        k = (app.lower(), e["id"])
        a = apps.setdefault(k, {"app": app, "hang": e["id"] == 1002, "n": 0, "mods": {}, "exc": {},
                                "last": None, "path": d.get("AppPath") or (v[10] if len(v) > 10 else "")})
        a["n"] += 1
        if module:
            a["mods"][module] = a["mods"].get(module, 0) + 1
        if exc:
            a["exc"][exc] = a["exc"].get(exc, 0) + 1
        if e["when"] and (a["last"] is None or e["when"] > a["last"]):
            a["last"] = e["when"]
    for a in apps.values():
        mod = max(a["mods"], key=a["mods"].get) if a["mods"] else ""
        exc = max(a["exc"], key=a["exc"].get) if a["exc"] else ""
        found.append({
            "kind": "hang" if a["hang"] else "app", "severity": "medium" if a["n"] >= 5 else "low",
            "title": f"{a['app']} {'stopped responding' if a['hang'] else 'crashed'}",
            "why": _app_why(a["app"], mod, exc, a["hang"]),
            "advice": _app_advice(mod, a["hang"], a["path"]), "module": mod, "exception": exc, "path": a["path"],
            "when": a["last"], "count": a["n"], "key": f"app:{a['app'].lower()}:{a['hang']}"})

    found.sort(key=lambda f: f["when"] or _dt.datetime.min, reverse=True)
    pat = instability(found)
    if pat:
        found.insert(0, pat)
    return found, crash_summary(found, days)


def instability(found, days=30):
    """The detective's verdict across everything: many unrelated programs crashing, together with
    blue screens of different kinds, points at the hardware (CPU, memory, overclock), not at any
    one program. Returns a finding, or None when the crashes don't look like that."""
    now = _dt.datetime.now()
    recent = [f for f in found if f["when"] and (now - f["when"]).days < days]
    apps = {f["title"].rsplit(" crashed", 1)[0].lower() for f in recent if f["kind"] == "app"}
    codes = {f.get("code") for f in recent if f["kind"] == "bsod"}
    bsods = sum(f["count"] for f in recent if f["kind"] == "bsod")
    whea = sum(f["count"] for f in recent if f["kind"] == "whea")
    restarts = sum(f["count"] for f in recent if f["kind"] == "restart")
    if not (whea or (len(apps) >= 4 and (len(codes) >= 2 or bsods + restarts >= 3))):
        return None
    bits = []
    if len(apps) >= 2:
        bits.append(f"{len(apps)} different programs")
    if bsods:
        bits.append(f"Windows itself ({bsods} blue screen{'s' if bsods != 1 else ''}"
                    + (f" with {len(codes)} different stop codes" if len(codes) > 1 else "") + ")")
    if whea:
        bits.append(f"the hardware ({whea} error report{'s' if whea != 1 else ''})")
    who = ", ".join(bits[:-1]) + (" and " if len(bits) > 1 else "") + bits[-1] if bits else "Your PC"
    return {"kind": "pattern", "severity": "high", "title": "Your PC looks unstable, not just one program",
            "why": f"In the last {days} days {who} crashed in unrelated places. When crashes are spread "
                   "like this, the cause is usually the hardware or its settings, not any one program.",
            "advice": "Turn off CPU and memory overclocks (including XMP/EXPO), update the BIOS, check "
                      "temperatures, and run Windows Memory Diagnostic. If it continues, a CPU core or "
                      "memory stick may be faulty.",
            "when": max(f["when"] for f in recent), "count": len(recent), "key": "pattern"}


def _bsod_advice(code):
    if code in (0x116, 0x117, 0x113, 0x119):
        return "Update or reinstall the graphics driver (Drivers page). If it continues, check GPU temperatures and power."
    if code in (0x124, 0x101, 0x7F):
        return "Remove CPU and memory overclocks (including XMP/EXPO), update the BIOS, and check temperatures."
    if code in (0x1A, 0x50, 0x139, 0x13A):
        return "Run Windows Memory Diagnostic, and turn off memory overclocks (XMP/EXPO) to test."
    if code in (0x133, 0x154, 0xEF):
        return "Update the storage (SSD/chipset) driver and the SSD's firmware, and check the drive's health."
    return "Check the Drivers page for updates, especially graphics, network and chipset drivers."


def _app_why(app, mod, exc, hang):
    if hang:
        return "The program stopped responding and Windows closed it."
    m = (mod or "").lower()
    if m in ("ntdll.dll", "kernelbase.dll", "ucrtbase.dll", "msvcrt.dll") or m.startswith("vcruntime"):
        return f"It crashed inside a Windows library ({mod}), which usually means a bug in the program itself."
    if any(m.startswith(p) for p in ("nvwgf", "nvoglv", "atio", "amdxx", "igd", "d3d", "dxgi")):
        return f"It crashed inside the graphics driver ({mod})."
    if mod and mod.lower() != (app or "").lower():
        return f"It crashed inside {mod}."
    return "It crashed in its own code."


def _app_advice(mod, hang, path=""):
    m = (mod or "").lower()
    win = os.environ.get("SystemRoot", r"C:\Windows").lower()
    if path and (path.lower().startswith(win) or "\\windowsapps\\microsoft." in path.lower()
                 or "windows defender" in path.lower()):
        return "It's part of Windows. Keep Windows Update current; Windows restarts it on its own."
    if any(m.startswith(p) for p in ("nvwgf", "nvoglv", "atio", "amdxx", "igd")):
        return "Update the graphics driver on the Drivers page."
    if m.startswith("vcruntime") or m.startswith("msvcp"):
        return "Update the Visual C++ runtimes on the Updates page, then the program."
    if hang:
        return "Update the program. If it hangs often, check free memory and disk space."
    return "Update the program on the Updates page, or reinstall it."


def crash_summary(found, days=90):
    now = _dt.datetime.now()
    recent = [f for f in found if f["when"] and (now - f["when"]).days < 30 and f["kind"] != "pattern"]
    bsod = sum(f["count"] for f in recent if f["kind"] == "bsod")
    restarts = sum(f["count"] for f in recent if f["kind"] == "restart")
    whea = sum(f["count"] for f in recent if f["kind"] == "whea")
    apps = sum(f["count"] for f in recent if f["kind"] in ("app", "hang"))
    score = 100 - min(45, bsod * 15) - min(25, restarts * 6) - min(25, whea * 3) - min(15, apps)
    score = max(0, score)
    if any(f["kind"] == "pattern" for f in found):
        verdict = "Your PC looks unstable, not just one program"
    elif bsod or restarts or whea:
        top = max((f for f in recent if f["kind"] in ("bsod", "restart", "whea")),
                  key=lambda f: ({"whea": 3, "bsod": 2, "restart": 1}[f["kind"]], f["count"]), default=None)
        verdict = top["title"] if top else ""
    elif apps:
        verdict = "Windows is stable; a few programs crashed"
    else:
        verdict = "No crashes in the last 30 days"
    return {"score": score, "bsod": bsod, "restarts": restarts, "whea": whea, "apps": apps,
            "verdict": verdict, "days": days}


# ---- Boot Story ---------------------------------------------------------------------------------
_BOOT_KIND = {101: "app", 102: "driver", 103: "service", 104: "cache", 105: "core", 106: "optimization",
              107: "app", 108: "device", 109: "device", 110: "core"}


def scan_boot(boots=12, log=None):
    """Recent boots and what slowed them: ([boot], [degrader]) newest boot first.
    boot: {when, total_s, main_s, post_s, degraded}; degrader: {name, kind, boots, avg_s, max_s, file}
    Raises NeedsAdmin without administrator rights (Windows only lets administrators read it)."""
    note = log or (lambda *_a: None)
    note("Reading Windows' boot timings")
    ev = read_events("Microsoft-Windows-Diagnostics-Performance/Operational", 120,
                     ids=(100,) + tuple(_BOOT_KIND), max_events=900)
    if not ev and not is_admin():
        raise NeedsAdmin("Windows only lets administrators read its boot timings")
    starts = sorted([e for e in ev if e["id"] == 100 and e["when"]], key=lambda e: e["when"], reverse=True)
    out = []
    for e in starts[:boots]:
        d = e["d"]
        total = _int(d.get("BootTime"), 0) / 1000.0
        main = _int(d.get("MainPathBootTime"), 0) / 1000.0
        post = _int(d.get("BootPostBootTime"), 0) / 1000.0
        if total <= 0:
            continue
        out.append({"when": e["when"], "total_s": total, "main_s": main, "post_s": post,
                    "degraded": _int(d.get("IsDegradation"), 0) == 1 or str(d.get("IsDegradation")).lower() == "true"})
    note("Finding what slowed them")
    deg = {}
    for e in ev:
        if e["id"] not in _BOOT_KIND or not e["when"]:
            continue
        d = e["d"]
        name = d.get("FriendlyName") or d.get("Name") or ""
        if not name:
            continue
        extra = _int(d.get("DegradationTime"), 0) / 1000.0
        total = _int(d.get("TotalTime"), 0) / 1000.0
        k = name.lower()
        g = deg.setdefault(k, {"name": name, "kind": _BOOT_KIND[e["id"]], "boots": 0, "sum": 0.0, "max": 0.0,
                               "file": d.get("Name") or "", "last": None})
        g["boots"] += 1
        g["sum"] += extra or total
        g["max"] = max(g["max"], extra or total)
        if g["last"] is None or e["when"] > g["last"]:
            g["last"] = e["when"]
    degr = [{"name": g["name"], "kind": g["kind"], "boots": g["boots"], "avg_s": g["sum"] / g["boots"],
             "max_s": g["max"], "file": g["file"], "last": g["last"]} for g in deg.values()]
    degr.sort(key=lambda g: g["avg_s"] * min(g["boots"], 5), reverse=True)
    return out, degr


def boot_summary(boots):
    if not boots:
        return {"last": None, "avg": None, "best": None, "trend": 0.0}
    last = boots[0]["total_s"]
    avg = sum(b["total_s"] for b in boots) / len(boots)
    best = min(b["total_s"] for b in boots)
    older = boots[len(boots) // 2:]
    newer = boots[:max(1, len(boots) // 2)]
    trend = (sum(b["total_s"] for b in newer) / len(newer)) - (sum(b["total_s"] for b in older) / len(older)) \
        if older else 0.0
    return {"last": last, "avg": avg, "best": best, "trend": trend}


# ---- Privacy Radar ------------------------------------------------------------------------------
PRIVACY_CAPS = (("webcam", "Camera"), ("microphone", "Microphone"), ("location", "Location"),
                ("graphicsCaptureProgrammatic", "Screen capture"))
_CS = r"Software\Microsoft\Windows\CurrentVersion\CapabilityAccessManager\ConsentStore"


def _filetime(v):
    try:
        v = int(v)
    except (TypeError, ValueError):
        return None
    if v <= 0:
        return None
    try:
        return (_dt.datetime(1601, 1, 1) + _dt.timedelta(microseconds=v // 10)).replace(
            tzinfo=_dt.timezone.utc).astimezone().replace(tzinfo=None)
    except (OverflowError, ValueError):
        return None


def _app_label(key, packaged):
    if packaged:
        base = key.split("_")[0]
        parts = base.split(".")
        pretty = parts[-1] if len(parts) > 1 else base
        known = {"WindowsCamera": "Camera", "WindowsSoundRecorder": "Sound Recorder", "SkypeApp": "Skype",
                 "MicrosoftTeams": "Microsoft Teams", "MSTeams": "Microsoft Teams", "ZuneVideo": "Films & TV",
                 "WindowsMaps": "Maps", "Windows.Photos": "Photos", "ScreenSketch": "Snipping Tool",
                 "BingWeather": "Weather", "Win32WebViewHost": "Web view host", "OutlookForWindows": "Outlook",
                 "immersivecontrolpanel": "Windows Settings", "CBS": "Windows", "XboxGamingOverlay": "Xbox Game Bar",
                 "Client.CBS": "Windows", "Windows.Client.CBS": "Windows", "LockApp": "Lock screen"}
        return known.get(pretty, known.get(base.split(".", 1)[-1], re.sub(r"(?<=[a-z])(?=[A-Z])", " ", pretty)))
    path = key.replace("#", "\\")
    name = os.path.basename(path)
    return name, path


def scan_privacy(log=None):
    """Every app Windows has recorded using a sensitive device: [use] newest first.
    use: {cap, cap_label, app, path, packaged, start, stop, live, allowed, machine}"""
    note = log or (lambda *_a: None)
    out = []
    if winreg is None:
        return out
    for cap, label in PRIVACY_CAPS:
        note(f"Reading {label.lower()} use")
        for hive, machine in ((winreg.HKEY_CURRENT_USER, False), (winreg.HKEY_LOCAL_MACHINE, True)):
            try:
                root = winreg.OpenKey(hive, _CS + "\\" + cap)
            except OSError:
                continue
            with root:
                for name, _ in _subkeys(root):
                    if name == "NonPackaged":
                        try:
                            npk = winreg.OpenKey(root, "NonPackaged")
                        except OSError:
                            continue
                        with npk:
                            for exe, _ in _subkeys(npk):
                                rec = _use_record(npk, exe)
                                if rec:
                                    nm, path = _app_label(exe, False)
                                    out.append(dict(rec, cap=cap, cap_label=label, app=_exe_pretty(nm, path), path=path,
                                                    packaged=False, machine=machine))
                        continue
                    rec = _use_record(root, name)
                    if rec:
                        out.append(dict(rec, cap=cap, cap_label=label, app=_app_label(name, True), path="",
                                        packaged=True, machine=machine, package=name))
    out.sort(key=lambda u: u["start"] or _dt.datetime.min, reverse=True)
    # one row per app and device (HKCU and HKLM can both have it; an app updated into a new
    # folder, like Discord's app-1.0.x, is still one app): the newest use, and how many were kept
    rows = {}
    for u in out:
        k = (u["cap"], u["app"].lower())
        if k in rows:
            rows[k]["times"] += 1
            continue
        u["times"] = 1
        rows[k] = u
    return list(rows.values())


def file_description(path):
    """A program file's own name for itself (its version resource's FileDescription or ProductName)."""
    try:
        import ctypes
        from ctypes import wintypes
        ver = ctypes.windll.version
        size = ver.GetFileVersionInfoSizeW(path, None)
        if not size:
            return ""
        buf = ctypes.create_string_buffer(size)
        if not ver.GetFileVersionInfoW(path, 0, size, buf):
            return ""
        p, n = ctypes.c_void_p(), wintypes.UINT()
        if not ver.VerQueryValueW(buf, "\\VarFileInfo\\Translation", ctypes.byref(p), ctypes.byref(n)) or n.value < 4:
            langs = [(0x0409, 0x04B0)]
        else:
            arr = ctypes.cast(p, ctypes.POINTER(ctypes.c_ushort * 2)).contents
            langs = [(arr[0], arr[1]), (0x0409, 0x04B0)]
        for lang, cp in langs:
            for field in ("FileDescription", "ProductName"):
                q = f"\\StringFileInfo\\{lang:04x}{cp:04x}\\{field}"
                if ver.VerQueryValueW(buf, q, ctypes.byref(p), ctypes.byref(n)) and n.value > 1:
                    t = ctypes.wstring_at(p, n.value - 1).strip()
                    if t and not re.fullmatch(r"[\w.-]*(shipping|launcher|client)[\w.-]*", t, re.I):
                        return t
    except Exception:
        pass
    return ""


def _exe_pretty(name, path=""):
    if path and os.path.isfile(path):
        d = file_description(path)
        if d and len(d) <= 48:
            return d
    base = os.path.splitext(name)[0]
    base = re.sub(r"(Client)?-Win64-Shipping$|-Win64$|_retail_?$", "", base, flags=re.I) or base
    known = {"chrome": "Google Chrome", "msedge": "Microsoft Edge", "firefox": "Firefox", "discord": "Discord",
             "zoom": "Zoom", "teams": "Microsoft Teams", "ms-teams": "Microsoft Teams", "slack": "Slack",
             "obs64": "OBS Studio", "steam": "Steam", "steamwebhelper": "Steam", "brave": "Brave",
             "opera": "Opera", "whatsapp": "WhatsApp", "telegram": "Telegram", "spotify": "Spotify",
             "explorer": "File Explorer", "claude": "Claude", "nvcontainer": "NVIDIA", "skype": "Skype"}
    return known.get(base.lower(), base[:1].upper() + base[1:])


def _subkeys(key):
    i = 0
    while True:
        try:
            n = winreg.EnumKey(key, i)
        except OSError:
            return
        yield n, None
        i += 1


def _use_record(parent, name):
    try:
        k = winreg.OpenKey(parent, name)
    except OSError:
        return None
    with k:
        vals = {}
        for v in ("LastUsedTimeStart", "LastUsedTimeStop", "Value"):
            try:
                vals[v] = winreg.QueryValueEx(k, v)[0]
            except OSError:
                pass
    start = _filetime(vals.get("LastUsedTimeStart"))
    if start is None:
        return None
    stop = _filetime(vals.get("LastUsedTimeStop"))
    live = stop is None or stop < start
    return {"start": start, "stop": None if live else stop, "live": live,
            "allowed": str(vals.get("Value", "Allow")).lower() != "deny"}


def privacy_settings_uri(cap):
    return {"webcam": "ms-settings:privacy-webcam", "microphone": "ms-settings:privacy-microphone",
            "location": "ms-settings:privacy-location",
            "graphicsCaptureProgrammatic": "ms-settings:privacy-graphicscaptureprogrammatic"}.get(cap, "ms-settings:privacy")


def duration_text(start, stop, now=None):
    if start is None:
        return ""
    end = stop or now or _dt.datetime.now()
    s = max(0, int((end - start).total_seconds()))
    if s < 60:
        return f"{s} s"
    if s < 3600:
        return f"{s // 60} min"
    h, m = divmod(s // 60, 60)
    return f"{h} h {m} min" if m else f"{h} h"


# ---- Hardware Health ----------------------------------------------------------------------------
_DISKS_PS = r"""
$out = @()
$disks = Get-PhysicalDisk -ErrorAction SilentlyContinue
foreach ($d in $disks) {
  $r = $null; try { $r = $d | Get-StorageReliabilityCounter -ErrorAction Stop } catch { if ($_.Exception.Message -match 'not available|denied|unauthorized') { $deny = $true } }
  $out += [pscustomobject]@{ name=$d.FriendlyName; media=[string]$d.MediaType; bus=[string]$d.BusType; health=[string]$d.HealthStatus;
    op=[string]($d.OperationalStatus -join ','); size=[int64]$d.Size; id=[string]$d.DeviceId;
    wear=$(if($r){$r.Wear}else{$null}); temp=$(if($r){$r.Temperature}else{$null}); tempmax=$(if($r){$r.TemperatureMax}else{$null});
    hours=$(if($r){$r.PowerOnHours}else{$null}); rerr=$(if($r){$r.ReadErrorsUncorrected}else{$null}); werr=$(if($r){$r.WriteErrorsUncorrected}else{$null});
    starts=$(if($r){$r.StartStopCycleCount}else{$null}); denied=[bool]$deny }
}
ConvertTo-Json -InputObject @($out) -Compress
"""


def scan_disks():
    out = []
    for d in _list(_ps(_DISKS_PS, timeout=60)):
        if not isinstance(d, dict):
            continue
        wear, hours = d.get("wear"), d.get("hours")
        life = None
        if isinstance(wear, (int, float)) and isinstance(hours, (int, float)) and 0 < wear < 100 and hours > 200:
            life = hours * (100 - wear) / wear          # power-on hours left at the same pace
        d["life_hours"] = life
        out.append(d)
    return out


def scan_battery():
    """{design, full, cycles, wear_pct, name} or None on a PC without a battery."""
    path = os.path.join(tempfile.gettempdir(), f"orbit_battery_{os.getpid()}.xml")
    try:
        r = subprocess.run(["powercfg", "/batteryreport", "/xml", "/output", path], capture_output=True,
                           text=True, creationflags=CREATE_NO_WINDOW, timeout=45)
        if r.returncode != 0 or not os.path.isfile(path):
            return None
        root = ET.parse(path).getroot()
    except (OSError, subprocess.SubprocessError, ET.ParseError):
        return None
    finally:
        try:
            os.remove(path)
        except OSError:
            pass

    def tag(el, name):
        for c in el.iter():
            if c.tag.split("}")[-1] == name:
                return (c.text or "").strip()
        return ""
    bats = [el for el in root.iter() if el.tag.split("}")[-1] == "Battery"]
    if not bats:
        return None
    b = bats[0]
    design, full = _int(tag(b, "DesignCapacity")) or 0, _int(tag(b, "FullChargeCapacity")) or 0
    if design <= 0:
        return None
    return {"name": tag(b, "Id") or "Battery", "design": design, "full": full,
            "cycles": _int(tag(b, "CycleCount"), None), "wear_pct": max(0.0, 100.0 * (1 - full / design))}


def scan_health(log=None):
    """{'disks': [...], 'battery': {...} or None, 'admin_needed': bool}"""
    note = log or (lambda *_a: None)
    note("Reading drive health")
    try:
        disks = scan_disks()
    except NeedsAdmin:
        disks = []
    note("Reading battery health")
    bat = scan_battery()
    return {"disks": disks, "battery": bat,
            "admin_needed": any(d.get("denied") for d in disks) or (bool(disks) and all(d.get("wear") is None and d.get("temp") is None for d in disks))}


def _main(argv):
    what = argv[1] if len(argv) > 1 else "crashes"
    if what == "crashes":
        f, s = scan_crashes(log=print)
        print(s)
        for x in f[:25]:
            print(f"{x['when']}  [{x['severity']}] {x['title']} x{x['count']}\n     {x['why']}\n     -> {x['advice']}")
    elif what == "boot":
        try:
            b, d = scan_boot(log=print)
        except NeedsAdmin as e:
            print("needs admin:", e)
            return
        print(boot_summary(b))
        for x in b:
            print(x)
        for x in d[:15]:
            print(x)
    elif what == "privacy":
        for u in scan_privacy(log=print)[:40]:
            print(f"{u['cap_label']:15} {u['app'][:30]:30} {ago(u['start']):16} {duration_text(u['start'], u['stop']):10} live={u['live']} allowed={u['allowed']} {u['path'][:60]}")
    elif what == "health":
        h = scan_health(log=print)
        print(json.dumps(h, default=str, indent=1))


if __name__ == "__main__":
    _main(sys.argv)
