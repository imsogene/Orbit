"""Write the Windows version-info block PyInstaller puts in Orbit.exe (its Properties > Details:
product name, version, description, copyright), from APP_VERSION in pdu_core.py.

    python tools\\version_info.py build\\version_info.txt

An exe with no version info at all is one of the things antivirus heuristics count against it."""
import os
import re
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)

PRODUCT = "Orbit"
COMPANY = "Orbit"
DESCRIPTION = "Orbit - PC cleanup, apps, drivers and status"


def app_version():
    with open(os.path.join(ROOT, "pdu_core.py"), encoding="utf-8") as fh:
        m = re.search(r'^APP_VERSION = "([0-9][0-9.]*)"', fh.read(), re.M)
    if not m:
        raise SystemExit("APP_VERSION not found in pdu_core.py")
    return m.group(1)


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, "build", "version_info.txt")
    ver = app_version()
    nums = (ver.split(".") + ["0", "0", "0", "0"])[:4]
    tup = ", ".join(str(int(n)) for n in nums)
    dotted = ".".join(nums)
    text = f"""# UTF-8 (made by tools/version_info.py from APP_VERSION {ver})
VSVersionInfo(
  ffi=FixedFileInfo(filevers=({tup}), prodvers=({tup}), mask=0x3f, flags=0x0, OS=0x40004,
                    fileType=0x1, subtype=0x0, date=(0, 0)),
  kids=[
    StringFileInfo([StringTable('040904B0', [
      StringStruct('CompanyName', {COMPANY!r}),
      StringStruct('FileDescription', {DESCRIPTION!r}),
      StringStruct('FileVersion', {dotted!r}),
      StringStruct('InternalName', 'Orbit'),
      StringStruct('LegalCopyright', {f"Copyright (c) {time.strftime('%Y')} {COMPANY}"!r}),
      StringStruct('OriginalFilename', 'Orbit.exe'),
      StringStruct('ProductName', {PRODUCT!r}),
      StringStruct('ProductVersion', {ver!r})])]),
    VarFileInfo([VarStruct('Translation', [1033, 1200])])
  ]
)
"""
    os.makedirs(os.path.dirname(os.path.abspath(out)), exist_ok=True)
    with open(out, "w", encoding="utf-8") as fh:
        fh.write(text)
    print(f"Version info for {PRODUCT} {ver} written to {out}")


if __name__ == "__main__":
    main()
