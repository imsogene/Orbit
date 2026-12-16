# Phase 6: the Drivers engine, rebuilt better than the Python one

The Python app's driver code (`pdu_core.py` lines 92–800 and 2823–2905, and the Drivers page in
`driver_updater.py`) was read in full. Each part below lists what Python does, what's weak about it, and
what the C++ engine does instead.

Chosen (16 Dec 2026): problem devices and hiding an update. Not chosen: old driver packages, backing up all drivers.

Kept on purpose, so a PC moving from the Python app loses nothing:
- the history entries: "Installed N driver update(s)" and "Started the {maker} driver {version} install";
- their undo: `{"type": "driver", "backups": [...]}`, or `{"type": "restore"}` when only a restore point was made;
- the backups folder `Backups\Drivers\<yyyymmdd-hhmmss>_<device>` and its 120-day clean-up;
- the restore point name "Before driver update (Orbit)";
- the `driver_backup` setting (on by default) and the "Restore point first" switch.

## Common to every part

- **No PowerShell and no console windows.** Python starts PowerShell twice per scan and once per
  restore point. The C++ engine calls Windows directly: SetupAPI for devices, the Windows Update Agent
  COM API for updates, `SRSetRestorePointW` for restore points, WinHTTP for the makers' sites.
- Scanner and job on worker threads with **Stop that really stops** (Python can't interrupt the
  Windows Update search; it only drops the result when it returns).
- Tests run on fakes: a fake Windows Update (interface, like the fake winget), a fake web (`http::set_fetcher`),
  fake device lists, and a temp settings folder. They never search or install real updates, make a
  restore point, export or roll back a real driver.

## 1. Installed drivers

| Python | C++ |
|---|---|
| PowerShell `Get-CimInstance Win32_PnPSignedDriver` → JSON (3–10 s, a console process) | **SetupAPI**: `SetupDiGetClassDevs(DIGCF_ALLCLASSES \| DIGCF_PRESENT)` and device properties (`DEVPKEY_Device_DriverVersion`, `DriverDate`, `DriverProvider`, `DriverInfPath`, `HardwareIds`, `Class`, `Manufacturer`, `FriendlyName`/`DeviceDesc`). Same fields and same filter (devices with a name), well under a second |
| Only the first hardware ID kept | Every hardware ID and compatible ID kept, used for matching updates (below) |
| — | Each device's **problem code** (`CM_Get_DevNode_Status`: e.g. code 28 "no driver installed", code 10 "can't start"), and whether its driver is Microsoft's inbox one or a maker's `oemNN.inf` |

Parity check: the device list compared with Python's on this PC (name, class, version, date, provider, INF).

## 2. Windows Update drivers

| Python | C++ |
|---|---|
| `Microsoft.Update.Session` through pywin32; search `IsInstalled=0 and Type='Driver' and IsHidden=0` | The same search through the COM interfaces directly |
| Search can't be stopped; a 5-minute timeout leaves the thread running | `BeginSearch` + `RequestAbort`: Stop really stops the search |
| Install searches again, then one long `Download()` and `Install()` with no progress | The search's own update objects are kept, so there's no second search; `BeginDownload`/`BeginInstall` with **progress per driver** (percent and which one), and Stop between drivers |
| Updates matched to devices **by name** (for backups); two identical devices or a renamed one are missed | Matched by **hardware ID** (`IWindowsDriverUpdate::DriverHardwareID`) against every device's IDs, with the name as a fallback |
| Result codes 2/3 = OK, a reboot flag | Same codes and texts, plus the HRESULT turned into words (e.g. 0x80240022 "all updates failed", 0x8024402C "no connection") |

## 3. The makers' own drivers (Intel, NVIDIA, AMD)

The same sources, rules and safety checks as Python, ported:

- **Intel**: the catalog Intel's Driver & Support Assistant reads (`dsadata.intel.com/data/en`, a zip
  with `software-configurations.json`); hardware-ID patterns with wildcards; the Windows 11/10 64-bit
  tag; SHA-1 from the catalog and an Intel signature both required. Wi-Fi falls back to Intel's
  page. Zip packages are unpacked with a path check.
  - Python reads zips with its own library. C++ gets a small, tested **inflate (zip) reader** in
    Orbit.Core (no new dependency), checked against Python's zlib output.
- **NVIDIA**: the lookup nvidia.com's driver search uses (product list, then `DriverManualLookup`, WHQL
  + DCH, Windows 11 = 135 / Windows 10 = 57); the download must be signed by NVIDIA.
- **AMD**: the newest Adrenalin minimal-setup link from AMD's driver page; the installed release from
  `RadeonSoftwareVersion`; the download must be signed by AMD.
- Improvements:
  - the three checks run **at the same time** (Python: one after another);
  - downloads use WinHTTP with the hash worked out while downloading, and Stop;
  - the signature check is the native one already used by Startup (`WinVerifyTrust` + signer name), not a probe through the startup-entry code;
  - a download already in %TEMP% that matches its hash is reused.
- The maker's own installer is opened, exactly like Python (it asks its own questions).

## 4. Before installing: restore point and backup

| Python | C++ |
|---|---|
| PowerShell `Checkpoint-Computer`, after lifting Windows' "one restore point per 24 h" limit and putting it back | WMI's `SystemRestore.CreateRestorePoint` (what `Checkpoint-Computer` calls), with the same limit lifted and put back. Proved by its sequence number |
| "System Protection is off" found by matching error text | Found from the result code; turning it on uses the SystemRestore WMI class (`Enable`) over COM |
| `pnputil /export-driver oemNN.inf` for each device's current driver | Same tool (it's Windows' own and handles every file the INF lists), started without a window; one export per driver package even when several devices share it |
| Roll back with `UpdateDriverForPlugAndPlayDevicesW` + `INSTALLFLAG_FORCE` | Same call. When the device no longer answers to the saved hardware ID, its other IDs are tried. Wired into History's Undo |

## 5. The page

- Scan screen with steps (installed drivers, Windows Update, Intel, NVIDIA, AMD), each ticked off with its result.
- **Updates**: one group per kind of device (Network, Display, Audio… the same `driver_kind` names),
  each update with its device, maker, version, date and size; tick and Install. The Install question
  asks whether to make a restore point first, and offers to turn System Protection on when it's off
  (Python: a switch in the header). Each row shows how it went ("Installed", "Failed · …").
- **Installed**: every device's driver grouped by kind, version on the right.
- History entries and Undo exactly as listed at the top.

## Extras to choose from

1. **Problem devices**: list devices Device Manager marks with a problem (no driver, can't start,
   disabled), at the top of the page, each with what the code means. A missing driver is searched
   on Windows Update with the rest.
2. **Hide an update**: right-click an update → "Don't offer this again", using Windows Update's own
   hidden flag (Settings' "Hide updates" works the same way), with Undo.
3. **Old driver packages**: list driver packages in the Windows driver store that no device uses any
   more (old graphics drivers are often 1–2 GB each), with their size; remove the ticked ones with
   `pnputil /delete-driver` after an export to `Backups\Drivers`. Never the one a device is using.
4. **Back up all drivers**: one button that exports every maker's driver (`pnputil /export-driver *`)
   to a folder the user picks, to reinstall after a clean Windows install.

## Results (16 Dec 2026)

### Engine
- `Orbit.Core`:
  - `drivers.h/.cpp`: devices, Windows Update, restore points, backups, roll back, the scan and the install;
  - `driver_vendors.cpp`: Intel, NVIDIA, AMD and the checked downloads;
  - `zip.h/.cpp`: the zip reader;
  - `http::download`, `win::file_hash_hex`.
- **Devices:** the same 251 devices as Python's PowerShell list on this PC, in 0.3 s instead of 2.6 s.
  - Dates are a day later than Python's: WMI moved them back by the time zone. The C++ dates are
    the INF's own, as Device Manager shows them.
  - On 4 devices the maker is the INF's real maker (NVIDIA, Realtek) where WMI said "Microsoft".
- **The whole scan** took 10.5 s here (Python: 10.0 s). Windows Update's search takes most of it and
  varies from run to run. The makers' checks finish within 0.7 s of it, since they run alongside.
- **One package, every device:** an update for a hardware ID reaches every device with that ID, so
  all of them are backed up. The package is exported once, and roll back forces it once.
- **Problem devices:** 7 on this PC, all read correctly:
  - 6 with no driver (code 28): Intel chipset parts;
  - 1 that can't start (code 10).

### Checks
- `native/tools/parity/check_drivers.py`: ALL IDENTICAL against Python on Intel's real catalog, for
  Windows 11 and 10. It covers:
  - the catalog updates and the Wi-Fi package;
  - finding the Wi-Fi adapters and the NVIDIA and AMD cards;
  - NVIDIA version numbers, full and 3-part versions, and device kinds.
- The zip reader unpacks Intel's real catalog byte-identically to Python's `zipfile` (15 ms).
- **Tests:** 6 new, 53 in all, 0 failures. They run on a fake device list, a fake Windows Update, a
  fake PC and a fake web, and cover:
  - zips, including damaged ones and refused unsafe paths;
  - the makers' lookups;
  - the scan;
  - backup and roll back;
  - the install flow, including a failed restore point stopping it, System Protection turned on,
    an unsigned download deleted, and the history entries;
  - Undo, for both roll back and hiding.
- **The page:** driven by UI Automation in both themes, read-only. It covered the scan, the results,
  the folds and the filter.

### Not done on real data
- No driver was installed, and no restore point, backup, roll back or hide was made: this PC had no
  driver updates to offer.
- The Install question was not shown in the app for that reason; its engine path is covered by the
  tests.
