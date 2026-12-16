# Phase 8: the Insights engines, rebuilt better than the Python ones

The Python app's `pdu_insights.py` (765 lines) and its four tabs in `driver_updater.py` were read.
Each tool below lists what Python does, what's weak about it, and what the C++ engine does instead.

Chosen (16 Dec 2026): what caused each blue screen, the stability timeline, and the live privacy alert.
Not chosen: exporting a report.

Kept on purpose, parity-tested on this PC's own logs and registry, read-only:
- the Crash Detective's rules: stop-code names and advice, grouping, the "your PC looks unstable" verdict, the score;
- the Boot Story's numbers and what slowed each boot;
- the Privacy Radar's list (one row per app and device, its names for apps);
- the Health tab's drive and battery figures.

## Common to all four

- **No PowerShell and no console windows.** Python starts PowerShell five times (three event-log
  queries, the boot log, the drive counters) and `powercfg` once. Each PowerShell start alone takes
  1–3 s.
  - Event logs: **`EvtQuery` / `EvtRender`** (wevtapi), with the same filters as XPath.
  - Event text: `EvtFormatMessage`, only for the few events whose message holds a detail
    (WHEA's component, Kernel-Power's APIC ID).
- The four scans run at the same time. Each reports "needs administrator" instead of failing, as
  Python does.
- Tests read fake event XML and a fake registry key. The parity script compares the real logs and
  registry with Python's findings, read-only.

## 1. Crash Detective

| Python | C++ |
|---|---|
| Three PowerShell `Get-WinEvent` runs, each event turned into XML in PowerShell, then JSON | One `EvtQuery` per log; each event's XML parsed with XmlLite (as in Startup) |
| Blue screens, unexpected restarts, WHEA hardware errors, app crashes and hangs; the rules above | The same rules, ported line by line |
| The dump file's path, as text | The dump's path, plus whether the file is still there and its size |

## 2. Boot Story

| Python | C++ |
|---|---|
| PowerShell over Diagnostics-Performance (100 = a boot, 101–110 = what slowed it) | The same events through `EvtQuery`; the same summary (last, average, best, trend) |

## 3. Privacy Radar

| Python | C++ |
|---|---|
| The CapabilityAccessManager registry (camera, microphone, location, screen capture) | Same keys, read directly; the same app names (version-resource descriptions, the known-names table) |

## 4. Hardware Health

| Python | C++ |
|---|---|
| PowerShell `Get-PhysicalDisk` + `Get-StorageReliabilityCounter` | The same Windows classes (`MSFT_PhysicalDisk`, `MSFT_StorageReliabilityCounter`) through WMI over COM |
| `powercfg /batteryreport` written to a temp XML file and parsed | The battery driver asked directly (`IOCTL_BATTERY_QUERY_INFORMATION`): design capacity, full charge, cycles; no file, no process |

## Extras to choose from

1. **What caused each blue screen:** read the minidump files in `Windows\Minidump`, as
   BlueScreenView does. Each blue screen then gets:
   - its stop code and parameters;
   - the driver it stopped in (from the dump's module list and exception address);
   - that driver's maker and version.
2. **Stability timeline:** a day-by-day stability score for the last 90 days, from the same events,
   as Windows' Reliability Monitor shows it, so you can see when problems started (e.g. after a
   driver update).
3. **Live privacy alert:** while Orbit is open, a notice the moment an app starts using the camera
   or microphone. It watches the same registry keys for changes, at no cost while nothing happens.
4. **Export a report:** everything Insights found as one text file, to send to support or a forum.

## Results (16 Dec 2026)

### Engines
- `Orbit.Core`:
  - `insights.h/.cpp`: event logs through `EvtQuery`, the four tools, the stability timeline, the
    live privacy watch;
  - `dumps.h/.cpp`: kernel dump files.
- **No PowerShell, no `powercfg`.** On this PC:

  | Scan | C++ | Python |
  |---|---|---|
  | Crashes | 0.1 s | 1.4 s |
  | Privacy | 0.1 s | 19.6 s (first run; Python reads the app files cold) |
  | Drives | 0.2 s | 1.3 s |

- **Parity** (`tools/parity/check_insights.py`): ALL IDENTICAL against Python on this PC's real
  logs, registry and drives:
  - 10 crash findings, field by field, and the summary;
  - the boot check (both need administrator rights here);
  - 75 privacy rows;
  - 6 drives.
- **The drives' "needs administrator" flag:** without rights, Windows returns no reliability
  counters at all (Python got an error), so an empty answer without administrator rights counts as
  "needs administrator".
- **Blue screen cause:**
  - The dump reader finds the driver list's entry size by checking that every entry makes sense,
    because the size differs between Windows versions.
  - It names the driver at the address the stop code gives, or the first non-kernel driver on the
    stack.
  - When anything doesn't add up, it says nothing rather than guess.
- **Stability timeline:** this is Windows' own Reliability Monitor index
  (`Win32_ReliabilityStabilityMetrics`), not an invented score. This PC has about 30 days of it, and
  it drops from 10 to 1.4 this week.
- **Live privacy alert:**
  - A watcher waits on Windows' registry change notice for the camera and microphone keys.
  - The notice comes from Orbit's tray icon.
  - It's switched on the Privacy page, and the choice is kept in a new `privacy_alert` setting
    (C++ only; the Python app drops it when it saves).

### Checks
- **Tests:** 5 new, 64 in all, 0 failures. They cover:
  - fake events: a blue screen and its duplicate Kernel-Power event, a power-button restart, WHEA
    errors from one core, graphics-driver crashes, a hang;
  - fake boots;
  - privacy records under a test key, including the live watcher seeing a new app start;
  - hand-built small dumps, including a damaged one.
- **The pages:** all four were checked in the app in both themes, read-only, including opening a
  finding and the weekly stability fold.

### Not done on real data
- **The dump reader** has only seen hand-built dumps. This PC's `MEMORY.DMP` and Minidump folder
  need administrator rights, and `MEMORY.DMP` is a full dump: its header gives the stop code, but
  not the driver.
- **Boot timings and drive wear** need administrator rights, so they weren't read here.
- **The live alert** was tested against a test key, not a real camera or microphone.
