"""Parity check for the Apps engines: the C++ port (Orbit.Tests.exe's tool modes) against the Python
app's own pdu_core functions, for the parts kept on purpose:

  - the leftover rules (find_leftovers) on a throwaway fake PC built in a temp folder: its own user
    profile, Program Files, ProgramData, AppData, Start menu, desktops, Documents and Saved Games,
    with removed and still-installed programs, publisher folders, shortcuts and dot folders;
  - the name rules behind them (_norm_name, _never) on tricky names;
  - Task Manager's startup-impact file (parse_startup_info) on a made-up StartupInfo XML.

Both sides run as separate processes with the same environment; their answers must match. Nothing is
deleted or changed anywhere, the fake PC is only read (and removed at the end), and the registry
lookups use program names no real program has.

    py -3.14 native/tools/parity/check_apps.py [Debug|Release]
"""
import json
import os
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
CONFIG = sys.argv[1] if len(sys.argv) > 1 and not sys.argv[1].startswith("--") else "Debug"
EXE = os.path.join(ROOT, "native", "bin", "x64", CONFIG, "Orbit.Tests", "Orbit.Tests.exe")
HKCU = 18446744071562067969   # winreg.HKEY_CURRENT_USER on 64-bit Python


def py_side(task, arg):
    sys.path.insert(0, ROOT)
    import pdu_core as C
    with open(arg, encoding="utf-8") as f:
        data = json.load(f)
    if task == "leftovers":
        C.sys.executable = r"C:\nonexistent-orbit-dir\python.exe"   # (this app's own folder: never offered)
        out = C.find_leftovers(data["removed"], data["installed"])
    elif task == "names":
        out = [[C._norm_name(n), C._never(n)] for n in data]
    elif task == "impact":
        out = {k: [round(v["cpu"], 9), round(v["disk"], 3)] for k, v in C.parse_startup_info(data["xml"]).items()}
    else:
        raise SystemExit("unknown task")
    sys.stdout.write(json.dumps(out))


def run_py(task, arg, env):
    r = subprocess.run([sys.executable, os.path.abspath(__file__), "--py", task, arg], capture_output=True, env=env,
                       timeout=600)
    if r.returncode:
        raise SystemExit(f"Python side failed ({task}): {r.stderr.decode('utf-8', 'replace')[-2000:]}")
    return json.loads(r.stdout.decode("utf-8"))


def run_cpp(args, env):
    r = subprocess.run([EXE] + args, capture_output=True, env=env, timeout=600)
    if r.returncode:
        raise SystemExit(f"C++ side failed ({args[0]}): exit {r.returncode:#x} {r.stderr.decode('utf-8', 'replace')[-2000:]}")
    return json.loads(r.stdout.decode("utf-8"))


def mk(path, data=b"x" * 1000):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as f:
        f.write(data)


def fake_pc(base):
    """A fake PC and the programs on it. Returns (env, removed, installed)."""
    home = os.path.join(base, "Users", "Pat")
    pf, pf86 = os.path.join(base, "Program Files"), os.path.join(base, "Program Files (x86)")
    pd = os.path.join(base, "ProgramData")
    local, roaming = os.path.join(home, "AppData", "Local"), os.path.join(home, "AppData", "Roaming")
    public = os.path.join(base, "Users", "Public")
    for d in (pf, pf86, pd, local, roaming, os.path.join(home, "AppData", "LocalLow"), os.path.join(home, "Desktop"),
              os.path.join(public, "Desktop"), os.path.join(home, "Documents", "My Games"),
              os.path.join(home, "Saved Games"), os.path.join(base, "Windows")):
        os.makedirs(d, exist_ok=True)
    menu_u = os.path.join(roaming, "Microsoft", "Windows", "Start Menu", "Programs")
    menu_c = os.path.join(pd, "Microsoft", "Windows", "Start Menu", "Programs")
    env = dict(os.environ, ProgramFiles=pf, ProgramW6432=pf, **{"ProgramFiles(x86)": pf86}, ProgramData=pd,
               LOCALAPPDATA=local, APPDATA=roaming, USERPROFILE=home, HOMEDRIVE="", HOMEPATH="", PUBLIC=public,
               OneDrive=os.path.join(home, "OneDrive"), SystemRoot=os.path.join(base, "Windows"))

    # removed programs (names no real program has)
    zq = os.path.join(pf, "Zyqtor Labs", "Zyqtor Studio")
    mk(os.path.join(zq, "zyqtor.exe"))
    mk(os.path.join(zq, "plugins", "a.dll"))
    mk(os.path.join(local, "Zyqtor Studio", "cache.bin"))
    mk(os.path.join(roaming, "Zyqtor Labs", "Zyqtor Studio", "settings.json"))      # publisher folder, only this
    mk(os.path.join(home, "Documents", "Zyqtor Studio", "project.zq"))               # yours: offered, not ticked
    mk(os.path.join(home, ".zyqtorstudio", "state"))                                 # dot folder
    mk(os.path.join(menu_u, "Zyqtor Studio.lnk"), b"L\0\0\0 link")
    mk(os.path.join(home, "Desktop", "Zyqtor Studio.lnk"), b"L\0\0\0")
    mk(os.path.join(public, "Desktop", "ZQ launcher.lnk"),
       ("XXXX" + zq + "\\zyqtor.exe").encode("utf-16-le"))                          # points into the folder
    mk(os.path.join(menu_c, "Zyqtor Labs", "Zyqtor Studio.lnk"), b"L")               # publisher's Start menu folder

    qv = os.path.join(pf86, "Quavlin Synth 2 (x64)")
    mk(os.path.join(qv, "quavlin.dll"))
    mk(os.path.join(pd, "Quavlin Synth", "presets.bin"))
    mk(os.path.join(roaming, "Quavlin Synth 2", "x.cfg"))
    mk(os.path.join(home, "Saved Games", "Quavlin Synth", "save1"))

    # a removed program whose "install folder" is a shared one (must not be offered)
    vst = os.path.join(pf, "VSTPlugins")
    mk(os.path.join(vst, "Brelvox Reverb.dll"))
    mk(os.path.join(vst, "Other.dll"))

    # still installed: its folders and its publisher's folders are never offered
    keep = os.path.join(pf, "Zyqtor Labs", "Zyqtor Player")
    mk(os.path.join(keep, "player.exe"))
    mk(os.path.join(local, "Zyqtor Player", "c.bin"))
    # a never-offered name and an unrelated folder
    mk(os.path.join(local, "Temp", "zyqtor studio.tmp"))
    mk(os.path.join(local, "Unrelated App", "u.bin"))

    def prog(name, pub, loc, sub):
        return {"id": f"HKCU|256|{sub}", "name": name, "version": "1.0", "publisher": pub, "location": loc,
                "hive": HKCU, "view": 256, "subkey": sub, "guid": None, "uninstall": "", "quiet": ""}

    removed = [prog("Zyqtor Studio 4.2.1 (x64)", "Zyqtor Labs, Inc.", zq, "OrbitParityZyqtorStudio"),
               prog("Quavlin Synth 2", "Quavlin Audio GmbH", qv, "OrbitParityQuavlin"),
               prog("Brelvox Reverb", "Brelvox", vst, "OrbitParityBrelvox")]
    installed = [prog("Zyqtor Player", "Zyqtor Labs, Inc.", keep, "OrbitParityZyqtorPlayer"),
                 prog("Unrelated Thing", "Someone", os.path.join(pf, "Unrelated Thing"), "OrbitParityUnrelated")]
    return env, removed, installed


NAMES = ["Foo Bar 2.3 (x64)", "Avid Pro Tools 2024.6.0", "  .NET Framework  ", "x86", "Common Files", "VST3 Presets",
         "Zyqtor-Studio_v4.2.1", "Steinberg", "Ünïcødé Tool 1.0", "version 5", "Café Software", "My Games", ".net",
         "64-bit Thing", "Python 3.14.0 (64-bit)", "Microsoft Visual C++ 2015-2022", "Data", "plug-ins", "",
         "App (Beta) 1.2.3.4", "foo.bar.baz", "3D Objects"]

IMPACT_XML = """<?xml version="1.0" encoding="utf-8"?>
<StartupData xmlns="http://schemas.microsoft.com/xyz">
  <Process Name="C:\\Program Files\\Zyq\\zyq.exe" PID="1">
    <CpuUsage Units="us">1500000</CpuUsage>
    <DiskUsage Units="KB">2048</DiskUsage>
    <Process Name="%SystemRoot%\\child.EXE">
      <CpuUsage Units="ms">250</CpuUsage>
      <DiskUsage Units="MB">1.5</DiskUsage>
    </Process>
  </Process>
  <Process Name="C:\\Program Files\\Zyq\\zyq.exe" PID="2"><CpuUsage Units="s">0.5</CpuUsage></Process>
  <Process Name="C:\\no-usage.exe"/>
  <Process Name="notanexe.dll"><CpuUsage>9</CpuUsage></Process>
  <Process Name="D:\\Bad.exe"><CpuUsage Units="us">abc</CpuUsage><DiskUsage>100</DiskUsage></Process>
</StartupData>
"""


def main():
    if not os.path.isfile(EXE):
        raise SystemExit(f"Build first: {EXE} is missing")
    base = tempfile.mkdtemp(prefix="orbit-apps-parity-")
    fails = 0
    try:
        env, removed, installed = fake_pc(base)
        case = os.path.join(base, "case.json")
        with open(case, "w", encoding="utf-8") as f:
            json.dump({"removed": removed, "installed": installed}, f)
        py = run_py("leftovers", case, env)
        cpp = run_cpp(["--leftovers", case], env)
        key = lambda it: (it["kind"], os.path.normcase(it["path"]))  # noqa: E731
        pys, cps = {key(i): i for i in py}, {key(i): i for i in cpp}
        print(f"leftovers: Python {len(py)}, C++ {len(cpp)}")
        for k in sorted(set(pys) | set(cps)):
            a, b = pys.get(k), cps.get(k)
            if a != b:
                fails += 1
                print("  DIFF", k, "\n    py :", a, "\n    cpp:", b)
        for i in py:
            print(f"  {'ticked' if i['tick'] else 'offered'}: {os.path.relpath(i['path'], base)}  ({i['why']})")

        names = os.path.join(base, "names.json")
        with open(names, "w", encoding="utf-8") as f:
            json.dump(NAMES, f)
        a, b = run_py("names", names, env), run_cpp(["--norm-names", names], env)
        for n, x, y in zip(NAMES, a, b):
            if x != y:
                fails += 1
                print("  NAME DIFF", repr(n), x, y)
        print(f"names: {len(NAMES)} checked")

        imp = os.path.join(base, "impact.json")
        with open(imp, "w", encoding="utf-8") as f:
            json.dump({"xml": IMPACT_XML}, f)
        xml_file = os.path.join(base, "impact.xml")
        with open(xml_file, "w", encoding="utf-8") as f:
            f.write(IMPACT_XML)
        a = run_py("impact", imp, env)
        b = {k: [round(v[0], 9), round(v[1], 3)] for k, v in run_cpp(["--startup-info", xml_file], env).items()}
        if a != b:
            fails += 1
            print("  IMPACT DIFF\n    py :", a, "\n    cpp:", b)
        print(f"impact: {len(a)} programs")
    finally:
        shutil.rmtree(base, ignore_errors=True)
    print("ALL IDENTICAL" if not fails else f"{fails} DIFFERENCE(S)")
    sys.exit(1 if fails else 0)


if __name__ == "__main__":
    if len(sys.argv) > 3 and sys.argv[1] == "--py":
        py_side(sys.argv[2], sys.argv[3])
    else:
        main()
