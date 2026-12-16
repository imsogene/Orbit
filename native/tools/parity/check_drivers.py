"""Parity check for the Drivers engine: the C++ port (Orbit.Tests.exe --drivers-parity) against the
Python app's own functions, for the parts kept on purpose:

  - Intel's catalog rules (intel_catalog_updates, the Wi-Fi package pick) on Intel's real catalog,
    downloaded once, with this PC's devices and with made-up devices that older drivers than Intel's;
  - finding the Intel Wi-Fi adapters and the NVIDIA and AMD cards;
  - version numbers (full_version, version_tuple, nvidia_version) and device kinds (driver_kind).

Read-only: the catalog is downloaded to a temp file and removed; nothing on the PC changes.

    py -3.14 native/tools/parity/check_drivers.py [Debug|Release]
"""
import ast
import copy
import io
import json
import os
import subprocess
import sys
import tempfile
import urllib.request
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
CONFIG = sys.argv[1] if len(sys.argv) > 1 and not sys.argv[1].startswith("--") else "Debug"
EXE = os.path.join(ROOT, "native", "bin", "x64", CONFIG, "Orbit.Tests", "Orbit.Tests.exe")
sys.path.insert(0, ROOT)
import pdu_core as C  # noqa: E402  # pyright: ignore[reportMissingImports]


def driver_kind_from_app():
    """driver_kind and DRIVER_CLASS_NAMES from driver_updater.py, without starting the app."""
    src = open(os.path.join(ROOT, "driver_updater.py"), encoding="utf-8").read()
    tree = ast.parse(src)
    keep: list[ast.stmt] = [n for n in tree.body if (isinstance(n, ast.Assign) and any(getattr(t, "id", "") == "DRIVER_CLASS_NAMES" for t in n.targets))
            or (isinstance(n, ast.FunctionDef) and n.name == "driver_kind")]
    ns = {"re": __import__("re")}
    exec(compile(ast.Module(body=keep, type_ignores=[]), "driver_updater.py", "exec"), ns)
    return ns["driver_kind"]


def fake_devices(real):
    """This PC's devices, plus Intel ones with old drivers so the catalog rules have work to do."""
    out = copy.deepcopy(real)
    for d in real:
        ids = f"{d.get('HardWareID') or ''} {d.get('DeviceID') or ''}".upper()
        if "VEN_8086" in ids or "VID_8087" in ids:
            old = copy.deepcopy(d)
            old["DriverVersion"] = "1.0.0.0"
            old["DeviceName"] = (d.get("DeviceName") or "") + " (old)"
            out.append(old)
    out.append({"DeviceName": "AMD Radeon RX 7900 XTX", "DeviceClass": "DISPLAY", "DriverProviderName": "Advanced Micro Devices, Inc.",
                "Manufacturer": "AMD", "DriverVersion": "32.0.12033.1030", "DeviceID": "PCI\\VEN_1002&DEV_744C\\1",
                "HardWareID": "PCI\\VEN_1002&DEV_744C"})
    out.append({"DeviceName": "Intel(R) Wi-Fi 7 BE200 320MHz", "DeviceClass": "NET", "DriverProviderName": "Intel",
                "Manufacturer": "Intel Corporation", "DriverVersion": "23.0.0.1", "DeviceID": "PCI\\VEN_8086&DEV_272B\\1",
                "HardWareID": "PCI\\VEN_8086&DEV_272B&SUBSYS_00F48086&REV_1A"})
    return out


def main():
    if not os.path.exists(EXE):
        sys.exit(f"Build first: {EXE}")
    req = urllib.request.Request(C.INTEL_CATALOG_URL, headers={"User-Agent": C.BROWSER_UA})
    raw = urllib.request.urlopen(req, timeout=60).read()
    catalog = json.loads(zipfile.ZipFile(io.BytesIO(raw)).read("software-configurations.json"))
    real = C.get_installed_drivers()
    for d in real:          # (C++ keeps every hardware ID; the Python app only the first)
        d["HardwareIds"] = [d.get("HardWareID")] if d.get("HardWareID") else []
    devices = fake_devices(real)
    versions = ["32.0.16.2147", "24.90.0.3", "1.2", "", "10.0.26100.9974", "31.0.15.5222", "5", "abc12345678", "v1.2-beta3",
                "25.11.1", "1.2.3.4.5.6"]
    klasses = ["NET", "DISPLAY", "RAZER DEVICE", "UAD2DSP", "", "MidiEndpoint", "SoftwareComponent", "weird class", "  Net  ",
               "AUDIOPROCESSINGOBJECT", "Ports (COM & LPT)"]
    kind = driver_kind_from_app()
    failures = 0
    for win11 in (True, False):
        C.sys.getwindowsversion = (lambda b: (lambda: type("V", (), {"build": b})()))(22631 if win11 else 19045)
        want = {
            "intel": C.intel_catalog_updates(devices, catalog),
            "wifi": C.fetch_intel_latest(catalog),
            "intel_wifi": [d["DeviceName"] for d in C.find_intel_wifi(devices)],
            "nvidia_gpus": [d["DeviceName"] for d in C.find_nvidia_gpus(devices)],
            "amd_gpus": [d["DeviceName"] for d in C.find_amd_gpus(devices)],
            "nvidia_versions": [C.nvidia_version(v) for v in versions],
            "full": [list(C.full_version(v)) for v in versions],
            "v3": [list(C.version_tuple(v)) for v in versions],
            "kinds": [kind(k) for k in klasses],
        }
        with tempfile.NamedTemporaryFile("w", suffix=".json", delete=False, encoding="utf-8") as f:
            json.dump({"installed": devices, "catalog": catalog, "win11": win11, "versions": versions, "klasses": klasses}, f)
            path = f.name
        try:
            got = json.loads(subprocess.run([EXE, "--drivers-parity", path], capture_output=True, check=True).stdout.decode("utf-8"))
        finally:
            os.remove(path)
        for key in want:
            a, b = json.dumps(want[key], sort_keys=True), json.dumps(got[key], sort_keys=True)
            same = a == b
            n = len(want[key]) if isinstance(want[key], list) else 1
            print(f"{'Windows 11' if win11 else 'Windows 10'} {key:16} {'IDENTICAL' if same else 'DIFFERENT'} ({n})")
            if not same:
                failures += 1
                print("   python:", a[:600])
                print("   c++   :", b[:600])
    print("ALL IDENTICAL" if not failures else f"{failures} DIFFERENT")
    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()
