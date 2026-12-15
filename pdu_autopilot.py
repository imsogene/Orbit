"""Orbit Autopilot: a weekly look after the PC while you're away.

A Task Scheduler task (in Orbit's own folder, as the signed-in user, without administrator rights)
starts Orbit with --autopilot when the PC has been idle for a while. Orbit then, with no window:
    - clears the safe junk: Windows temp files over a day old, error reports, browser caches
      (anything in use is skipped; crash dumps are kept, Crash Detective reads them)
    - checks which apps have updates (and installs them, only if you turned that on)
    - reads the crash records and the drives' health, for the report
and saves a report that Orbit shows the next time you open it.

    python pdu_autopilot.py --dry-run     says what it would do, changes nothing (for testing)
"""
import json
import os
import subprocess
import sys
import time

import pdu_core as C
import pdu_insights as I

TASK = "Autopilot"
ARG = "--autopilot"
PLANS = {   # key: (menu label, short label, New-ScheduledTaskTrigger args)
    "sun": ("Every Sunday, when the PC is idle", "Sundays", "-Weekly -DaysOfWeek Sunday -At 11:00"),
    "wed": ("Every Wednesday, when the PC is idle", "Wednesdays", "-Weekly -DaysOfWeek Wednesday -At 11:00"),
    "daily": ("Every day, when the PC is idle", "Daily", "-Daily -At 11:00"),
}
CLEAN = ("temp", "wer", "chrome_cache", "edge_cache")     # never the Recycle Bin, cookies or crash dumps


def fmt_disk(n):
    for unit, div in (("TB", 1024 ** 4), ("GB", 1024 ** 3), ("MB", 1024 ** 2), ("KB", 1024)):
        if n >= div:
            v = n / div
            return f"{v:.1f} {unit}" if v < 100 else f"{v:,.0f} {unit}"
    return f"{n} B"


def report_path():
    base = C.settings_path()
    return os.path.join(os.path.dirname(base), "autopilot.json") if base else ""


def load_report():
    try:
        with open(report_path(), encoding="utf-8") as fh:
            r = json.load(fh)
        return r if isinstance(r, dict) else None
    except (OSError, ValueError):
        return None


def mark_seen():
    r = load_report()
    if r and not r.get("seen"):
        r["seen"] = True
        _save(r)


def _save(r):
    p = report_path()
    if not p:
        return
    tmp = p + ".tmp"
    with open(tmp, "w", encoding="utf-8") as fh:
        json.dump(r, fh, indent=1, default=str)
    os.replace(tmp, p)


def set_schedule(plan):
    """Create/replace the Autopilot task (plan from PLANS) or remove it (None). (ok, message)."""
    path, q = C.STARTUP_TASK_PATH, C._ps_quote
    if plan is None:
        try:
            C._powershell(f"Unregister-ScheduledTask -TaskPath {q(path)} -TaskName {q(TASK)} -Confirm:$false "
                          "-ErrorAction SilentlyContinue", timeout=60)
        except (OSError, subprocess.TimeoutExpired) as e:
            return False, str(e)
        return True, ""
    exe, args = C.self_launch_command()
    args = (args + " " + ARG).strip()
    script = (
        "$ErrorActionPreference='Stop'; $u=\"$env:USERDOMAIN\\$env:USERNAME\";"
        f" $a=New-ScheduledTaskAction -Execute {q(exe)} -Argument {q(args)};"
        f" $t=New-ScheduledTaskTrigger {PLANS[plan][2]};"
        " $p=New-ScheduledTaskPrincipal -UserId $u -LogonType Interactive -RunLevel Limited;"
        " $s=New-ScheduledTaskSettingsSet -StartWhenAvailable -RunOnlyIfIdle"
        " -IdleDuration (New-TimeSpan -Minutes 10) -IdleWaitTimeout (New-TimeSpan -Hours 8)"
        " -DontStopOnIdleEnd -AllowStartIfOnBatteries -ExecutionTimeLimit (New-TimeSpan -Hours 1);"
        f" Register-ScheduledTask -TaskPath {q(path)} -TaskName {q(TASK)}"
        f" -Description 'Autopilot, set in {C.APP_NAME}. plan:{plan}'"
        " -Action $a -Trigger $t -Principal $p -Settings $s -Force | Out-Null")
    try:
        rc, out, err = C._powershell(script, timeout=60)
    except (OSError, subprocess.TimeoutExpired) as e:
        return False, str(e)
    return (True, "") if rc == 0 else (False, (err or out or "Task Scheduler refused")[:300])


def run(install_updates=False, dry_run=False, log=print):
    """One Autopilot run. Returns the report it saved."""
    t0 = time.time()
    rep = {"t": t0, "seen": False, "cleaned": {}, "freed": 0, "updates": [], "installed": [], "failed": [],
           "crash": None, "disks": [], "errors": []}
    # 1. the safe junk
    for tid in CLEAN:
        try:
            st = C.analyze_target(tid) if dry_run else C.clean_target(tid)
            rep["cleaned"][tid] = st.get("bytes", 0)
            rep["freed"] += st.get("bytes", 0)
            log(f"{tid}: {st.get('bytes', 0):,} bytes" + (" (would free)" if dry_run else ""))
        except Exception as e:
            rep["errors"].append(f"{tid}: {e}")
    # 2. app updates
    try:
        rows = C.check_programs()[0]
        ups = [r for r in rows if r.get("status") == "update"]
        rep["updates"] = [{"name": r["name"], "from": r["installed"], "to": r["latest"], "id": r["id"]} for r in ups]
        log(f"{len(ups)} app updates")
        if install_updates and not dry_run:
            for r in ups:
                if not r.get("id"):
                    continue
                try:
                    rc = C.run_winget_upgrade(r["id"], lambda *_a: None)
                    ok = C.u32(rc) == 0 or C.u32(rc) in C.WINGET_RESTART_CODES
                except Exception as e:
                    ok = False
                    rep["errors"].append(f"{r['name']}: {e}")
                (rep["installed"] if ok else rep["failed"]).append(r["name"])
    except Exception as e:
        rep["errors"].append(f"updates: {e}")
    # 3. crashes and drives, for the report
    try:
        rep["crash"] = I.scan_crashes(30)[1]
    except Exception as e:
        rep["errors"].append(f"crashes: {e}")
    try:
        rep["disks"] = [{"name": d.get("name"), "health": d.get("health"), "wear": d.get("wear")}
                        for d in I.scan_disks()]
    except Exception as e:
        rep["errors"].append(f"drives: {e}")
    rep["took"] = time.time() - t0
    if not dry_run:
        _save(rep)
        freed = fmt_disk(rep["freed"])
        C.add_history(f"Autopilot: freed {freed}, {len(rep['updates'])} app update"
                      f"{'' if len(rep['updates']) == 1 else 's'} waiting",
                      "Ran while you were away", "clean")
    return rep


def summary_lines(rep):
    """[(label, text)] for the report card."""
    fmt = fmt_disk
    out = [("Freed", f"{fmt(rep.get('freed', 0))} of temp files, error reports and browser caches")]
    ups = rep.get("updates") or []
    if rep.get("installed"):
        out.append(("Updated", ", ".join(rep["installed"][:6]) + (" and more" if len(rep["installed"]) > 6 else "")))
    if ups and len(rep.get("installed") or []) < len(ups):
        names = [u["name"] for u in ups if u["name"] not in (rep.get("installed") or [])]
        out.append(("Updates waiting", f"{len(names)}: " + ", ".join(names[:5]) + (" and more" if len(names) > 5 else "")))
    elif not ups:
        out.append(("Updates", "Every app winget knows is up to date"))
    cr = rep.get("crash")
    if cr:
        out.append(("Stability", f"{cr.get('score', 100)}/100 · {cr.get('verdict', '')}"))
    bad = [d for d in rep.get("disks") or [] if (d.get("health") or "Healthy") != "Healthy"]
    out.append(("Drives", f"{bad[0]['name']} reports a problem" if bad else
                f"All {len(rep.get('disks') or [])} healthy" if rep.get("disks") else "Not read"))
    if rep.get("failed"):
        out.append(("Couldn't update", ", ".join(rep["failed"][:4])))
    return out


if __name__ == "__main__":
    r = run(dry_run="--dry-run" in sys.argv)
    for k, v in summary_lines(r):
        print(f"{k}: {v}")
