"""Parity check for the Clean pages: the C++ port (Orbit.Tests.exe's tool modes) against the Python app's
own pdu_core functions, on a throwaway "fake PC" built in a temp folder (its own user profile, AppData,
Chrome profiles, Program Files, Downloads and system drive, with old installers, leftovers, large
sparse files, duplicates, junctions, read-only and locked files). Both sides run as separate processes
with the same environment; their JSON must be identical.

    py -3.14 native/tools/parity/check_clean.py [Debug|Release]

Deleting is only ever done inside the temp folder: each side cleans its own identical copy, and what
is left must match. The real PC is only read (installed programs; the Recycle Bin's size). Two scratch
files go through the real Recycle Bin and are restored again (recycle / restore across the two apps).
"""
import ctypes
import json
import os
import random
import shutil
import stat
import subprocess
import sys
import tempfile
import time
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
CONFIG = sys.argv[1] if len(sys.argv) > 1 and not sys.argv[1].startswith("--") else "Debug"
EXE = os.path.join(ROOT, "native", "bin", "x64", CONFIG, "Orbit.Tests", "Orbit.Tests.exe")
NOW = time.time()
DAY = 86400


# ---------------------------------------------------------------- the Python side (run as a subprocess)
def py_side(task, args):
    sys.path.insert(0, ROOT)
    import pdu_core as C
    import threading
    if task == "fs-batch":
        import ntpath
        out = []
        for op, a in json.load(open(args[0], encoding="utf-8")):
            try:
                if op == "normcase": r = ntpath.normcase(a[0])
                elif op == "normpath": r = ntpath.normpath(a[0])
                elif op == "split": r = list(ntpath.split(a[0]))
                elif op == "splitext": r = list(ntpath.splitext(a[0]))
                elif op == "join": r = ntpath.join(a[0], a[1])
                elif op == "isabs": r = ntpath.isabs(a[0])
                elif op == "abspath": r = ntpath.abspath(a[0])
                elif op == "realpath": r = ntpath.realpath(a[0])
                elif op == "expandvars": r = ntpath.expandvars(a[0])
                elif op == "expanduser": r = ntpath.expanduser(a[0])
                elif op == "lower": r = a[0].lower()
                elif op == "isdir": r = os.path.isdir(a[0])
                elif op == "isfile": r = os.path.isfile(a[0])
                elif op == "exists": r = os.path.exists(a[0])
                elif op == "islink": r = os.path.islink(a[0])
                elif op == "isjunction": r = os.path.isjunction(a[0])
                elif op == "gettempdir": r = tempfile.gettempdir()
                elif op == "installer_kind": r = C._installer_kind(a[0], os.path.basename(a[0])) or ""
                elif op == "scandir":
                    r = []
                    for e in os.scandir(a[0]):
                        st = e.stat(follow_symlinks=False)
                        r.append([e.name, e.path, e.is_symlink(), e.is_junction(), e.is_dir(follow_symlinks=False),
                                  st.st_file_attributes, st.st_size, st.st_mtime, st.st_atime])
                else: r = "unknown op"
            except OSError:
                r = "error"
            out.append(r)
        return out
    if task == "clean-items": return C.clean_items(args[0])
    if task == "clean-item": return C.clean_item(args[0], json.load(open(args[1], encoding="utf-8")))
    if task == "walk-clean": return C.walk_clean(args[0], args[1] == "1", float(args[2]) or None)
    if task == "temp-roots": return C.temp_roots()
    if task == "programs":
        return C.read_installed_programs()
    if task == "junk":
        progs = json.load(open(args[0], encoding="utf-8"))
        items, stats = C.scan_junk(C.junk_context(), progs, threading.Event(), lambda *a: None, now=float(args[1]))
        return [items, stats]
    if task == "purge": return C.find_project_artifacts(args)
    if task == "purge-roots": return C.purge_roots()
    if task == "installers": return C.find_installers()
    if task == "remove-tree":
        try:
            C.remove_tree(args[0])
            return "ok"
        except OSError as e:
            return f"error: {e}"
    if task == "recycle":
        try:
            C.recycle(args[0])
            return "ok"
        except OSError as e:
            return f"error: {e}"
    if task == "restore": return list(C.restore_from_recycle(args[0]))
    raise SystemExit("unknown task " + task)


if len(sys.argv) > 1 and sys.argv[1] == "--py-side":
    result = py_side(sys.argv[2], sys.argv[3:])
    sys.stdout.buffer.write(json.dumps(result).encode("utf-8"))
    raise SystemExit(0)


# ---------------------------------------------------------------- running both
def run_py(task, *args, env):
    r = subprocess.run([sys.executable, os.path.abspath(__file__), "--py-side", task, *args], capture_output=True, env=env)
    if r.returncode:
        raise RuntimeError(f"python side {task} failed: {r.stderr.decode('utf-8', 'replace')[-2000:]}")
    return r.stdout.decode("utf-8")


def run_cpp(mode, *args, env):
    r = subprocess.run([EXE, mode, *args], capture_output=True, env=env)
    if r.returncode:
        raise RuntimeError(f"c++ {mode} failed: {r.stderr.decode('utf-8', 'replace')[-2000:]}")
    return r.stdout.decode("utf-8")


results = []


def compare(name, py_text, cpp_text, normalise=None):
    a, b = py_text, cpp_text
    if normalise:
        a, b = normalise(a), normalise(b)
    same = a == b
    results.append((name, same))
    print(f"  {'ok  ' if same else 'DIFF'}  {name}")
    if not same:
        pa, pb = json.loads(a), json.loads(b)
        if isinstance(pa, list) and isinstance(pb, list) and len(pa) == len(pb):
            for i, (x, y) in enumerate(zip(pa, pb)):
                if x == y:
                    continue
                if isinstance(x, list) and isinstance(y, list) and all(isinstance(v, str) for v in x + y):
                    print(f"        [{i}] only python: {sorted(set(x) - set(y))[:20]}")
                    print(f"        [{i}] only c++:    {sorted(set(y) - set(x))[:20]}")
                else:
                    print(f"        [{i}] python: {json.dumps(x)[:700]}")
                    print(f"        [{i}] c++:    {json.dumps(y)[:700]}")
        else:
            print("        python:", json.dumps(pa)[:1500])
            print("        c++:   ", json.dumps(pb)[:1500])
    return same


# ---------------------------------------------------------------- the fake PC
def set_sparse(path, size):
    """A file of `size` bytes that takes no space on disk (NTFS sparse)."""
    with open(path, "wb") as fh:
        k32 = ctypes.windll.kernel32
        import msvcrt
        h = msvcrt.get_osfhandle(fh.fileno())
        ret = ctypes.c_ulong(0)
        FSCTL_SET_SPARSE = 0x900C4
        if not k32.DeviceIoControl(ctypes.c_void_p(h), FSCTL_SET_SPARSE, None, 0, None, 0, ctypes.byref(ret), None):
            raise OSError("couldn't make a sparse file")
        fh.truncate(size)


def write(path, size=100, age_days: float = 400, content=None, atime_days=None):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    if size >= 50 * 1024 * 1024:
        set_sparse(path, size)
    else:
        with open(path, "wb") as fh:
            fh.write(content if content is not None else (b"x" * size))
    t = NOW - age_days * DAY
    os.utime(path, (NOW - (atime_days if atime_days is not None else age_days) * DAY, t))


def junction(link, target):
    subprocess.run(["cmd", "/c", "mklink", "/J", link, target], capture_output=True, check=True)


def build_fake_pc(base):
    rnd = random.Random(7)
    user = os.path.join(base, "user")
    local = os.path.join(user, "AppData", "Local")
    roam = os.path.join(user, "AppData", "Roaming")
    pd = os.path.join(base, "ProgramData")
    pf = os.path.join(base, "Program Files")
    pf86 = os.path.join(base, "Program Files (x86)")
    drive = os.path.join(base, "drive")
    temp = os.path.join(local, "Temp")
    for d in (user, local, roam, pd, pf, pf86, drive, temp):
        os.makedirs(d, exist_ok=True)
    # temp: old and new files, subfolders, read-only, a junction (never followed)
    write(os.path.join(temp, "old.tmp"), 5000)
    write(os.path.join(temp, "new.tmp"), 700, age_days=0.01)
    write(os.path.join(temp, "sub", "a.log"), 1234)
    write(os.path.join(temp, "sub", "deeper", "b.dat"), 4321)
    write(os.path.join(temp, "mixed", "old.bin"), 999)
    write(os.path.join(temp, "mixed", "fresh.bin"), 111, age_days=0.001)
    write(os.path.join(temp, "ro", "readonly.txt"), 50)
    os.chmod(os.path.join(temp, "ro", "readonly.txt"), stat.S_IREAD)
    write(os.path.join(temp, "locked", "inuse.txt"), 60)
    write(os.path.join(temp, "ünïcödé ✓", "file 日本.txt"), 77)
    os.makedirs(os.path.join(base, "outside"), exist_ok=True)
    write(os.path.join(base, "outside", "keep.txt"), 10)
    junction(os.path.join(temp, "jlink"), os.path.join(base, "outside"))
    # browsers
    for prof in ("Default", "Profile 1", "Profile x", "Guest Profile"):
        ud = os.path.join(local, "Google", "Chrome", "User Data", prof)
        write(os.path.join(ud, "Cache", "Cache_Data", "f_000001"), 30000)
        write(os.path.join(ud, "Code Cache", "js", "index"), 2000)
        write(os.path.join(ud, "Network", "Cookies"), 4096)
    write(os.path.join(local, "Microsoft", "Edge", "User Data", "Default", "GPUCache", "data_0"), 8192)
    # crash dumps, error reports, developer caches
    write(os.path.join(local, "CrashDumps", "app.exe.123.dmp"), 300000)
    write(os.path.join(local, "Microsoft", "Windows", "WER", "ReportArchive", "AppCrash_x", "Report.wer"), 1500)
    write(os.path.join(pd, "Microsoft", "Windows", "WER", "ReportQueue", "Kernel_y", "Report.wer"), 2500)
    write(os.path.join(local, "npm-cache", "_cacache", "index"), 40000)
    write(os.path.join(local, "pip", "Cache", "http", "x"), 300000)
    # leftovers
    write(os.path.join(local, "OldApp", "logs", "run.log"), 100)
    write(os.path.join(local, "SaveGameish", "save.dat"), 5000)
    write(os.path.join(roam, "Some Tool", "config.ini"), 300)
    write(os.path.join(roam, "GhostApp", "data.json"), 300)
    write(os.path.join(pd, "Vendor X", "cache.tmp"), 3000)
    os.makedirs(os.path.join(local, "EmptyThing"), exist_ok=True)
    write(os.path.join(pf, "Removed App", "readme.txt"), 400)
    write(os.path.join(pf, "Portable", "tool.exe"), 400)
    write(os.path.join(pf86, "Old 32", "lib.dll"), 400)
    write(os.path.join(user, "weird-folder", "notes.txt"), 20)
    # downloads, desktop, documents
    dl = os.path.join(user, "Downloads")
    write(os.path.join(dl, "SomeTool_Setup_x64.exe"), 3 * 1024 * 1024, age_days=90)
    write(os.path.join(dl, "random.exe"), 2 * 1024 * 1024, age_days=100)
    write(os.path.join(dl, "Unknown-1.2.3.msi"), 2 * 1024 * 1024, age_days=120)
    write(os.path.join(dl, "young_setup.exe"), 2 * 1024 * 1024, age_days=5)
    write(os.path.join(dl, "uninstall_me.exe"), 2000, age_days=5)
    write(os.path.join(dl, "big.iso"), 600 * 1024 * 1024, age_days=300, atime_days=250)
    write(os.path.join(dl, "huge.log"), 520 * 1024 * 1024, age_days=200)
    blob = bytes(rnd.getrandbits(8) for _ in range(1536 * 1024))
    write(os.path.join(dl, "copy1.bin"), content=blob, age_days=50)
    write(os.path.join(dl, "copy2.bin"), content=blob, age_days=10)
    write(os.path.join(user, "Documents", "copy3.bin"), content=blob, age_days=20)
    write(os.path.join(user, "Documents", "nearly.bin"), content=blob[:-1] + b"!", age_days=20)
    write(os.path.join(user, "Desktop", "inno.exe"), content=b"MZ....Inno Setup Setup Data....", age_days=3)
    write(os.path.join(user, "Desktop", "plain.exe"), content=b"MZ....nothing....", age_days=3)
    os.makedirs(os.path.join(user, "Documents", "zips"), exist_ok=True)
    with zipfile.ZipFile(os.path.join(user, "Documents", "zips", "pack.zip"), "w") as z:
        z.writestr("readme.txt", "x")
        z.writestr("bin/Setup.exe", "MZ")
    with zipfile.ZipFile(os.path.join(user, "Documents", "zips", "msi.zip"), "w") as z:
        z.writestr("Product.MSI", "x")
    with zipfile.ZipFile(os.path.join(user, "Documents", "zips", "plain.zip"), "w") as z:
        z.writestr("photo.jpg", "x")
    with open(os.path.join(user, "Documents", "zips", "broken.zip"), "wb") as fh:
        fh.write(b"PK\x03\x04 not really a zip")
    write(os.path.join(user, "Documents", "a", "b", "c", "deep_setup.msi"), 1000)
    write(os.path.join(user, "Documents", ".hidden", "hidden_setup.msi"), 1000)
    # projects
    src = os.path.join(user, "source")
    write(os.path.join(src, "web", "package.json"), 50)
    write(os.path.join(src, "web", "node_modules", "lib", "index.js"), 25000, age_days=200)
    write(os.path.join(src, "web", "dist", "bundle.js"), 8000, age_days=1)
    write(os.path.join(src, "rusty", "Cargo.toml"), 50)
    write(os.path.join(src, "rusty", "target", "debug", "app.exe"), 90000, age_days=30)
    write(os.path.join(src, "nobuild", "build", "x.o"), 500)
    write(os.path.join(src, "py", "venv", "pyvenv.cfg"), 50)
    write(os.path.join(src, "py", "venv", "Lib", "site.py"), 5000)
    write(os.path.join(src, "py", "__pycache__", "m.pyc"), 700)
    write(os.path.join(src, "dotnet", "App.csproj"), 50)
    write(os.path.join(src, "dotnet", "obj", "x.cache"), 1200)
    write(os.path.join(src, "dotnet", "bin", "Debug", "app.dll"), 3300)
    write(os.path.join(src, ".git", "node_modules", "x.js"), 99)
    # the fake system drive's top level
    write(os.path.join(drive, "Data", "old_setup.msi"), 2 * 1024 * 1024, age_days=100)
    write(os.path.join(drive, "Games", "steamapps", "big.pak"), 700 * 1024 * 1024, age_days=400)
    write(os.path.join(drive, "Windows", "skip.iso"), 600 * 1024 * 1024, age_days=400)
    write(os.path.join(drive, "proj", "package.json"), 10)
    write(os.path.join(drive, "proj", "node_modules", "big.bin"), 30 * 1024 * 1024 + 5, age_days=400)
    os.utime(os.path.join(drive, "proj", "node_modules"), (NOW - 400 * DAY, NOW - 400 * DAY))
    junction(os.path.join(drive, "LinkToData"), os.path.join(drive, "Data"))
    return {"user": user, "local": local, "roam": roam, "pd": pd, "pf": pf, "pf86": pf86, "drive": drive, "temp": temp}


def env_for(fake):
    env = dict(os.environ)
    for k in ("TMPDIR", "HOMEDRIVE", "HOMEPATH"):
        env.pop(k, None)
    env.update({"USERPROFILE": fake["user"], "LOCALAPPDATA": fake["local"], "APPDATA": fake["roam"],
                "ProgramData": fake["pd"], "ProgramFiles": fake["pf"], "ProgramFiles(x86)": fake["pf86"],
                "SystemDrive": fake["drive"].rstrip("\\"), "TEMP": fake["temp"], "TMP": fake["temp"]})
    return env


def relabel(base):
    """Replace the fake PC's own folder (in JSON text) with <BASE>, so two copies compare equal."""
    esc = json.dumps(base)[1:-1]
    return lambda text: text.replace(esc, "<BASE>")


def listing(root):
    """Every file and folder under root. (gen_py is pywin32's cache, written into TEMP by the Python app's
    own process when it loads, after the clean: not something either app cleaned or left.)"""
    out = []
    for d, dirs, files in os.walk(root):
        dirs[:] = [x for x in dirs if x != "gen_py"]
        rel = os.path.relpath(d, root)
        for f in sorted(files):
            out.append(os.path.join(rel, f))
        for x in sorted(dirs):
            out.append(os.path.join(rel, x) + "\\")
    return sorted(out)


def main():
    if not os.path.isfile(EXE):
        raise SystemExit(f"Build first: {EXE} is missing")
    scratch = tempfile.mkdtemp(prefix="orbit-clean-parity-")
    print("fake PC in", scratch)
    try:
        # 1. path functions (pure and on real files)
        print("path functions:")
        rnd = random.Random(3)
        parts = ["C:", "c:", "D:", "\\", "/", "\\\\", "//", ".", "..", "a", "B", "dir name", "x.y.z", ".hidden", "..d",
                 "日本", "ÄÖÜ", "İ", "ſ", "K", "?", "UNC", "server", "share", "~", "%USERPROFILE%", "$HOME", "${TEMP}", "'q'"]
        calls = []
        for _ in range(3000):
            p = "".join(rnd.choice(parts) + rnd.choice(["", "\\", "/"]) for _ in range(rnd.randint(0, 6)))
            op = rnd.choice(["normcase", "normpath", "split", "splitext", "join", "isabs", "expandvars", "lower", "abspath"])
            calls.append([op, [p, rnd.choice(parts)] if op == "join" else [p]])
        fake = build_fake_pc(os.path.join(scratch, "pc"))
        env = env_for(fake)
        for p in [fake["temp"], os.path.join(fake["temp"], "jlink"), os.path.join(fake["temp"], "jlink", "keep.txt"),
                  os.path.join(fake["temp"], "nope", "missing.txt"), fake["temp"].upper(), fake["temp"] + "\\..\\Temp",
                  os.path.join(fake["drive"], "LinkToData"), os.path.join(fake["user"], "Documents", "zips")]:
            for op in ("realpath", "isdir", "isfile", "exists", "islink", "isjunction", "scandir"):
                calls.append([op, [p]])
        for root, _d, files in os.walk(fake["user"]):
            for f in files:
                calls.append(["installer_kind", [os.path.join(root, f)]])
        calls.append(["gettempdir", []])
        calls.append(["expanduser", ["~\\x"]])
        calls.append(["expanduser", ["~other\\y"]])
        batch = os.path.join(scratch, "calls.json")
        with open(batch, "w", encoding="utf-8") as fh:
            json.dump(calls, fh)
        compare(f"{len(calls)} path calls", run_py("fs-batch", batch, env=env), run_cpp("--fs-batch", batch, env=env))

        # 2. the quick categories, read only
        print("quick categories (read only):")
        compare("temp_roots", run_py("temp-roots", env=env), run_cpp("--temp-roots", env=env))
        for tid in ("temp", "chrome_cache", "edge_cache", "chrome_cookies", "edge_cookies", "dumps", "wer", "dev_caches"):
            compare(f"clean_items({tid})", run_py("clean-items", tid, env=env), run_cpp("--clean-items", tid, env=env))

        # 3. the deeper look, read only, with a made-up list of installed programs
        print("deeper look (read only):")
        progs = [{"name": "Some Tool", "publisher": "Tools Inc", "location": ""},
                 {"name": "Vendor X Suite", "publisher": "Vendor X", "location": ""},
                 {"name": "Old 32", "publisher": "", "location": os.path.join(fake["pf86"], "Old 32")},
                 {"name": "AB", "publisher": "Microsoft Corporation", "location": ""}]
        pfile = os.path.join(scratch, "progs.json")
        with open(pfile, "w", encoding="utf-8") as fh:
            json.dump(progs, fh)
        compare("scan_junk", run_py("junk", pfile, str(NOW), env=env), run_cpp("--junk", pfile, repr(NOW), env=env))

        # 4. Purge and Installers, read only
        print("Purge and Installers (read only):")
        compare("purge_roots", run_py("purge-roots", env=env), run_cpp("--purge-roots", env=env))
        roots = [os.path.join(fake["user"], "source"), fake["drive"]]
        compare("find_project_artifacts", run_py("purge", *roots, env=env), run_cpp("--purge", *roots, env=env),
                normalise=lambda t: json.dumps([{k: v for k, v in a.items() if k != "recent"} for a in json.loads(t)]))
        compare("find_installers", run_py("installers", env=env), run_cpp("--installers", env=env))

        # 5. deleting: each side cleans its own identical copy
        print("deleting (each side on its own copy of the fake PC):")
        copies = {}
        for side in ("py", "cpp"):
            copies[side] = build_fake_pc(os.path.join(scratch, f"del_{side}"))
        locks = []
        for side in ("py", "cpp"):   # a file held open (in use): it must be skipped
            locks.append(open(os.path.join(copies[side]["temp"], "locked", "inuse.txt"), "rb"))
        outs = {}
        for side, runner, mode in (("py", run_py, "walk-clean"), ("cpp", run_cpp, "--walk-clean")):
            c = copies[side]
            outs[side] = runner(mode, os.path.join(c["temp"], "sub"), "1", "0", env=env_for(c))
        compare("walk_clean(delete) on a folder", outs["py"], outs["cpp"],
                normalise=lambda t: t.replace(json.dumps(copies["py"]["temp"])[1:-1], "<T>").replace(json.dumps(copies["cpp"]["temp"])[1:-1], "<T>"))
        for side in ("py", "cpp"):
            c = copies[side]
            env_s = env_for(c)
            items = json.loads((run_py if side == "py" else run_cpp)("clean-items" if side == "py" else "--clean-items", "temp", env=env_s))
            stats = []
            for it in items:
                f = os.path.join(scratch, f"item_{side}.json")
                with open(f, "w", encoding="utf-8") as fh:
                    json.dump(it, fh)
                stats.append(json.loads((run_py if side == "py" else run_cpp)("clean-item" if side == "py" else "--clean-item", "temp", f, env=env_s)))
            outs[side] = json.dumps([items, stats, listing(os.path.join(scratch, f"del_{side}"))])
        def norm_del(t):
            for side in ("py", "cpp"):
                t = t.replace(json.dumps(os.path.join(scratch, f"del_{side}"))[1:-1], "<BASE>")
            return t
        compare("clean_item over every temp item, and what's left", outs["py"], outs["cpp"], normalise=norm_del)
        for f in locks:
            f.close()
        for side in ("py", "cpp"):
            target = os.path.join(copies[side]["user"], "source", "rusty", "target")
            os.chmod(os.path.join(target, "debug", "app.exe"), stat.S_IREAD)
            outs[side] = (run_py if side == "py" else run_cpp)("remove-tree" if side == "py" else "--remove-tree", target, env=env)
            outs[side] = json.dumps([json.loads(outs[side]), os.path.exists(target)])
        compare("remove_tree (with a read-only file)", outs["py"], outs["cpp"])

        # 6. Recycle Bin round trips between the two apps (scratch files only)
        print("Recycle Bin round trips:")
        for a, b in (("py", "cpp"), ("cpp", "py")):
            f = os.path.join(scratch, f"recycle-me-{a}.txt")
            with open(f, "w") as fh:
                fh.write("orbit parity test")
            sent = (run_py if a == "py" else run_cpp)("recycle" if a == "py" else "--recycle", f, env=dict(os.environ))
            gone = not os.path.exists(f)
            back = (run_py if b == "py" else run_cpp)("restore" if b == "py" else "--restore", f, env=dict(os.environ))
            ok = json.loads(sent) == "ok" and gone and os.path.isfile(f) and json.loads(back)[0] is True
            results.append((f"recycled by {a}, restored by {b}", ok))
            print(f"  {'ok  ' if ok else 'FAIL'}  recycled by {a}, restored by {b}: {back}")
            if not ok:
                print("        the Recycle Bin's entries for it (read only):",
                      run_cpp("--recycle-list", os.path.basename(scratch), env=dict(os.environ)))
                if not os.path.exists(f):   # (put it back with the Python app's own restore, so nothing is left behind)
                    print("        put back by the Python app:", run_py("restore", f, env=dict(os.environ)))

        # 7. installed programs from the real registry (read only)
        print("installed programs (this PC's registry, read only):")
        compare("read_installed_programs", run_py("programs", env=dict(os.environ)), run_cpp("--programs", env=dict(os.environ)))
    finally:
        shutil.rmtree(scratch, ignore_errors=True)
    bad = [n for n, ok in results if not ok]
    print(f"\n{len(results) - len(bad)} of {len(results)} identical" + (f"; DIFFERENT: {bad}" if bad else ""))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
