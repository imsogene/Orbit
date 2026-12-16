"""Compare the C++ port with the Python app on THIS PC's own data, read only:
%APPDATA%\\ProDriverUpdater\\settings.json and history.json, and fresh `winget upgrade` / `winget list`
output. Prints whether they match; keeps nothing (the winget output goes to a temporary file that is
deleted). Nothing is changed.

    py -3.14 native/tools/parity/check_live.py [Debug|Release]
"""
import json
import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
sys.path.insert(0, ROOT)
import pdu_core  # noqa: E402

config = sys.argv[1] if len(sys.argv) > 1 else "Debug"
EXE = os.path.join(ROOT, "native", "bin", "x64", config, "Orbit.Tests", "Orbit.Tests.exe")


def cpp(*args):
    return subprocess.run([EXE, *args], capture_output=True, check=True).stdout.decode("utf-8")


ok = True
appdata = os.path.join(os.environ["APPDATA"], "ProDriverUpdater")
for name, loader in (("settings.json", "settings"), ("history.json", "history")):
    path = os.path.join(appdata, name)
    if not os.path.isfile(path):
        print(f"{name}: not on this PC, skipped")
        continue
    os.environ["DRIVER_UPDATER_SETTINGS"] = os.path.join(appdata, "settings.json")
    py = json.dumps(pdu_core.load_settings() if loader == "settings" else pdu_core.load_history())
    c = cpp("--load-" + loader, path)
    same = py == c
    ok &= same
    print(f"{name}: {'identical' if same else 'DIFFERENT'} ({len(py)} characters)")

for args, cols in ((["winget", "upgrade", "--include-unknown", "--accept-source-agreements"], 4),
                   (["winget", "list", "--accept-source-agreements"], 4)):
    raw = subprocess.run(args, capture_output=True, timeout=300).stdout
    text = raw.decode("utf-8", "replace").replace("\r\n", "\n").replace("\r", "\n")   # as run_cmd
    fd, tmp = tempfile.mkstemp(suffix=".txt")
    try:
        with os.fdopen(fd, "wb") as fh:
            fh.write(text.encode("utf-8"))
        items, saw = pdu_core.parse_winget_table(text, cols)
        py = json.dumps([items, saw])
        c = cpp("--parse-winget", tmp, str(cols))
    finally:
        os.remove(tmp)
    same = py == c
    ok &= same
    print(f"{' '.join(args[:2])}: {'identical' if same else 'DIFFERENT'} ({len(items)} rows)")
print("ALL IDENTICAL" if ok else "SOME DIFFER")
sys.exit(0 if ok else 1)
