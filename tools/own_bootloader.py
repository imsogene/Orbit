"""Make sure the installed PyInstaller uses a start-up program (bootloader) compiled on this PC.

The ready-made bootloader inside PyInstaller's pip download is byte-for-byte the one countless
malware samples ship with, so antivirus heuristics flag apps built with it. Compiling it here
gives Orbit.exe a start-up program no other file shares. Needs a C compiler: Visual Studio Build
Tools with "Desktop development with C++" (MSVC).

    python tools\\own_bootloader.py          (re)builds only when PyInstaller's version changed
    python tools\\own_bootloader.py --force  always rebuilds

A marker file in PyInstaller's folder records which version was compiled here; a later
'pip install --upgrade pyinstaller' that brings back the ready-made one is noticed and redone."""
import importlib.metadata
import os
import subprocess
import sys

MARK = "orbit-bootloader.txt"


def installed():
    try:
        ver = importlib.metadata.version("pyinstaller")
    except importlib.metadata.PackageNotFoundError:
        return None, None
    import PyInstaller
    return ver, os.path.dirname(PyInstaller.__file__)


def marked(folder, ver):
    try:
        with open(os.path.join(folder, MARK), encoding="utf-8") as fh:
            return fh.read().strip() == ver
    except OSError:
        return False


def main():
    force = "--force" in sys.argv
    ver, folder = installed()
    if ver and folder and marked(folder, ver) and not force:
        print(f"PyInstaller {ver} already uses a bootloader compiled on this PC.")
        return 0
    target = f"pyinstaller=={ver}" if ver else "pyinstaller"
    print(f"Compiling PyInstaller's bootloader from source ({target}); this takes a minute or two...")
    env = dict(os.environ, PYINSTALLER_COMPILE_BOOTLOADER="1")
    rc = subprocess.call([sys.executable, "-m", "pip", "install", "--force-reinstall", "--no-deps",
                          "--no-cache-dir", "--no-binary", "pyinstaller", target], env=env)
    if rc != 0:
        print("ERROR: compiling the bootloader failed. Install Visual Studio Build Tools with "
              "'Desktop development with C++', then run this again.")
        return 1
    ver, folder = installed()
    if not (ver and folder):
        print("ERROR: PyInstaller isn't installed after the build.")
        return 1
    with open(os.path.join(folder, MARK), "w", encoding="utf-8") as fh:
        fh.write(ver + "\n")
    print(f"PyInstaller {ver} now uses a bootloader compiled on this PC.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
