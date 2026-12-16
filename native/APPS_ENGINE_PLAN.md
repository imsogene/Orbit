# Phase 5: the Apps engines, rebuilt better than the Python ones

Chosen (16 Dec 2026): Store apps, deeper leftovers, and sign-in scheduled tasks shown read-only. Not chosen: a restore point before uninstalling, removing broken entries, skipping a version, a winget export file.

The Python app's Apps tools (`pdu_core.py`, `pdu_move.py`) were read in full. Each tool below lists what
Python does, what's weak about it, and what the C++ engine does instead. Kept on purpose, so a PC moving
from the Python app loses nothing:
- the history file and its undo entries;
- `.reg` backups in `Backups\`;
- Task Manager's own on/off flag for startup apps;
- the Task Scheduler folder `\PRO Driver Updater\` and its task names for delayed starts;
- the `.orbit` move file.

## Common to all four

- **winget stays the command line** (`winget.exe` and its tables, the Python code ported; the table
  parser is parity-tested since Phase 1).
  - winget's COM API was tried first. On this PC it starts, then refuses every call from an
    unpackaged exe with 0x80073D54 ("the process has no package identity"). Using it would mean
    giving Orbit a package identity, which is a bigger change than this phase.
  - Improvements kept on this path:
    - updates run with Stop;
    - deep searches run several at a time, with winget's retry rules;
    - failure reasons are read from the exit codes.
  - Measured here: the list of what's installed and what has updates takes about 8 s.
- **No PowerShell and no console windows.** Signatures, Task Scheduler, the registry, version numbers
  and Store apps all go through Windows APIs.
- Each tool is a scanner plus a job, on worker threads with Stop, exactly like the Clean pages.
- Tests run on a fake PC: a temp folder, a test registry key, and a fake winget behind an interface.
  They never install, uninstall, change a startup entry or touch the real settings.

## 1. Uninstaller

| Python | C++ |
|---|---|
| Registry programs only | Registry programs **plus Microsoft Store / MSIX apps** (`PackageManager.FindPackagesForUser`: removable apps only, no frameworks or system apps), removed with `RemovePackageAsync` |
| Size = the program's own `EstimatedSize` (often missing or wrong) | Install folder measured in the background (capped), with the registry figure as the fallback |
| Icons through ctypes | Icons through `SHGetFileInfo` / `PrivateExtractIcons`, cached and drawn in the list |
| Waits up to 30 s for the registry entry to vanish | The uninstaller runs in a **Job object**, so the engine knows when it *and every helper it starts* have finished (many copy themselves to %TEMP% and exit). Success is then the registry entry gone |
| One at a time from the page | A queue: tick several, they run one after another (quiet where offered), with a status per row |
| Leftovers: folders, Start-menu items, shortcuts, `Software\Publisher\Program` keys, the stale uninstall key | The same rules, ported and parity-tested on a fake PC, **plus** services and scheduled tasks whose program file was inside the removed folder and is now gone. Those are offered unticked and backed up first (task XML / `.reg`) |
| Leftovers go to the Recycle Bin; keys are exported first | Same, with Undo and Ctrl+Z |

## 2. Updates

| Python | C++ |
|---|---|
| `winget upgrade` + `winget list` text tables | Same commands and parser (COM API refused, see above); names cut with "…" are listed as "update by hand" |
| Deep search: one `winget search` process per unknown program (3 at a time, retried on clashes), then Chocolatey | The same rules (publisher match required) and the same 20-hour cache file, with Chocolatey read through WinHTTP |
| Python found by **launching** every interpreter, pip by launching `-m pip` | PEP 514 registry entries, `py` installs, PATH and the Store's Python, read from file versions and `pip-*.dist-info` (nothing launched) |
| Node by launching `node -v` / `npm -v` | `node.exe`'s file version and `node_modules\npm\package.json`, including nvm-windows' versions |
| .NET by launching `dotnet --list-runtimes/--list-sdks` | The `dotnet\shared\*\<ver>` and `dotnet\sdk\<ver>` folders, which is what those commands read |
| VC++ through a PowerShell script | The uninstall keys, directly |
| Download progress by watching %TEMP%\WinGet | Progress from winget's own lines (download, then install), with Stop |
| Failure reasons from a code table | The same table and `winget error` lookup |

## 3. Startup

| Python | C++ |
|---|---|
| Run keys and Startup folders | The same, plus **Store-app startup tasks** (what Task Manager shows) and **scheduled tasks that start at sign-in** (shown in their own group, read-only unless this app made them) |
| Signatures: one PowerShell call, up to 180 s | `WinVerifyTrust`, including catalog-signed Windows files, on a worker thread: under a second for a typical list |
| Startup impact: Task Manager's StartupInfo XML (needs admin) | Same source and rules, read with XmlLite |
| Delays: PowerShell `Register-ScheduledTask` | Task Scheduler COM (`ITaskService`); same folder, names and `startup-id:` text, so delays made by the Python app are still recognised |
| On/off: Task Manager's StartupApproved flag | Same bytes (ported), plus Undo for every switch |
| — | **Remove** an entry: the value is backed up as `.reg`, a shortcut goes to the Recycle Bin, and both can be undone. Asked first |
| — | Entries whose program is missing are flagged as **Needs a look**, with that filter tab kept |

## 4. Move

| Python | C++ |
|---|---|
| `.orbit` file: apps (winget ids by name match) and Orbit's settings | Same format, `version: 1` (files written by either app open in the other) |
| Install one at a time via `winget install`, text output | A queue with progress per app and Stop |

## Tests

- **Parity**, for the parts kept on purpose: the leftovers rules on a fake PC (a temp folder plus a
  test registry key), the startup-impact parse, the `.orbit` read and write, and the winget table parser
  (already checked since Phase 1). Each gets a `tool_modes` entry that `tools/parity/check_apps.py` compares with
  the Python functions.
- **Unit tests:**
  - every engine against a fake winget and fake places;
  - Job-object waiting with a dummy "uninstaller" that starts a child and exits;
  - the StartupApproved bytes;
  - a Task Scheduler round trip in a **test folder** (`\OrbitTest\`, deleted afterwards);
  - WinVerifyTrust on a signed Windows file, on an unsigned temp exe, and on a missing file.
- **On this PC, read-only:**
  - every scan, timed;
  - no update, uninstall, startup change or move run without your OK.

## Results (16 Dec 2026)

- **Built:** `startup`, `uninstall`, `tasks`, `updates`, `move`, `winget_backend`, `http` and `winutil`
  in Orbit.Core, and the four pages in `Orbit.App/AppsPages.cpp`.
- **Additions to the shared results list:**
  - program icons;
  - web links on rows;
  - extra action buttons;
  - a file picker and a choice dialog before an action;
  - Undo for startup switches, delays and removed tasks.
- **Python comparison** (`tools/parity/check_apps.py`): leftovers on a fake PC 10/10, name rules
  22/22 and the startup-impact file all match. On this PC the startup entries (18), the Programs
  list (6 updates, 78 up to date, 602 not trackable), Node.js, .NET and VC++ match the Python app
  row for row.
- **Python versions:** one difference on purpose. Python 3.15 from the Python Install Manager is
  found through its launcher, so the C++ version lists its real location.
- **Speed on this PC:**

  | Check | C++ | Python |
  |---|---|---|
  | Startup signatures | 0.7 s | 6.4 s |
  | Python check | 1.1 s | 5.2 s |
  | VC++ check | 3.9 s | 6.6 s |

  The program list takes 1.4 s, plus 1.7 s to measure folders, for 733 entries. winget's own
  lists take about 9 s on both.
- **Tests:** 47, all passing. The Apps tests run on a fake PC: a test registry key, a temp folder,
  fake winget and fake web answers.
  - One test makes a real Task Scheduler task in `\OrbitTest\`, pointing at a program that doesn't
    exist, and removes it straight away.
  - Afterwards nothing was left: no test keys, no files, no tasks.
- **Run on this PC** (Debug, not admin, both themes): every page scanned.
  - Uninstaller: 704 programs with icons.
  - Startup: 23 entries, 5 need a look.
  - Updates: 14 found.
  - Move: 704 apps, 125 reinstallable.
- **Not done on real data:**
  - no uninstall, update, startup change, move file or install was run on this PC (they're tested
    on the fake PC only);
  - switching a Store app's startup task writes the same registry value Task Manager does, but
    that hasn't been tried on this PC;
  - the Release (administrator) build wasn't run in this phase.
