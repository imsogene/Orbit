# Phase 9: Status, alerts, the health score and the Orbit view, rebuilt better than the Python ones

These Python pieces were read: the Status page (`StatusPage`) and its samplers (`cpu_times`,
`core_times`, `memory_status`, `process_snapshot`, `LiveCounters`, `ProcessTracker`), the sensors
(`read_sensors`), the system summary (`read_system_specs`), the live alerts (`AlertWatcher`,
`ALERT_DEFAULTS`), the health score (`health_score`, the `dash` results), and the Orbit view
(`BlackHoleWelcome`). `DESIGN_THREE` is on, so the Orbit view is the landing page; the older
three-card `WelcomePage` isn't shown, and isn't ported.

Chosen (16 Dec 2026): all four extras — graphics card temperature and fan, the 24-hour history, more
program columns, and gravitational lensing.

Kept on purpose, so a PC moving from the Python app loses nothing:
- the `alerts` settings and their meaning: CPU or memory above a threshold for 5 minutes, hot CPU
  or GPU, a drive filling up, at most one notice an hour each;
- the health score's rules and its `dash` history (parity-tested on made-up results);
- the eight cards and the program table;
- End task and Open file location.

## Common
- **No PowerShell and no helper programs.** Python started PowerShell for temperatures (every
  minute, and every few seconds while Status was open), PowerShell for the system summary (a few
  seconds), and `nvidia-smi` for the graphics card.
- Sampling runs on a worker thread, once a second while Status is on screen, and once every 5 s
  in the background for the alerts.

## 1. Live figures

| Python | C++ |
|---|---|
| CPU, per-core, memory and programs through `NtQuerySystemInformation` (ctypes) | The same calls, natively |
| Disk and network rates through PDH | Same |
| Graphics card: `nvidia-smi` (NVIDIA only), started as a process | **Any card's load** from PDH's GPU Engine counters (as Task Manager reads it), and its memory from DXGI (`QueryVideoMemoryInfo`) |
| CPU temperature: PowerShell over `Win32_PerfFormattedData_Counters_ThermalZoneInformation` | The same counter through PDH (`\Thermal Zone Information(*)\High Precision Temperature`) |
| System summary: one PowerShell CIM call (a few seconds) | The registry (CPU name), DXGI (graphics cards), SMBIOS (`GetSystemFirmwareTable`: model and memory modules) and WMI over COM only for what's left; well under a second |

## 2. Live alerts
- `AlertWatcher` is ported: the same rules and thresholds, and the same once-an-hour limit.
- Its notices come from the tray icon (the same path as the privacy alert), and its items are
  listed on Status.

## 3. Health score
- `health_score` is ported with the same points.
- Every page now records its results in `dash.res` the way the Python pages did, so the score is
  the same in both apps (e.g. `drivers.updates`, `startup.unverified`, `cleaner.bytes`).

## 4. The Orbit view
- Python paints a 2D picture each frame: a black hole with a glowing disc, the five sections'
  planets going round it, hover to slow and close in, click to open.
- C++ draws it **in 3D** with the planet renderer from Phase 2:
  - the five planets on a tilted orbit;
  - the disc drawn by a shader, with its far side bent up over the hole;
  - the same hover and click.

## Extras to choose from
1. **Graphics card temperature and fan:**
   - NVIDIA through NVML and AMD through ADLX, the libraries their drivers already install;
   - no administrator rights and no extra program;
   - Python only had NVIDIA, through `nvidia-smi`.
2. **24-hour history:** CPU, memory, graphics and temperatures saved once a minute in the
   background, so the charts can switch between the last minute, hour and day.
3. **More program columns:** each program's disk activity and graphics use (from PDH, as Task
   Manager shows them), next to memory and CPU.
4. **Gravitational lensing:** the stars behind the black hole bent by its pull, in the shader, in
   real time.

## Results (16 Dec 2026)

### Engines
- `Orbit.Core`:
  - `monitor.h/.cpp`: the live figures. CPU, cores, memory and programs come from the kernel's
    counters; disk, network, graphics load and temperature from PDH; the graphics card's
    temperature, fan, power and memory from NVIDIA's NVML; the system summary from the registry,
    DXGI, SMBIOS and the storage driver; power plans from `PowerEnumerate`; the network from
    `GetBestInterfaceEx`.
  - `status.h/.cpp`: the health score, the Status page's live score, each section's health for the
    Orbit view, the saved results (`dash`), the alerts and the 24-hour history.
- **No PowerShell, no `powercfg`, no `nvidia-smi`.** The system summary takes 9 ms (Python: a few
  seconds of PowerShell); the graphics card is read in about 1 ms.
- **GPU memory "used"** comes from NVML's version 2 call, which leaves out the driver's reserve, so it
  matches `nvidia-smi` (version 1 read about 425 MB higher here).
- **Parity:**
  - `tools/parity/check_status.py`, on this PC: system summary, power plans and graphics names and
    memory all identical; live temperatures and load within a degree or a percent; `ram_total` is a
    C++ extra.
  - `tools/parity/check_status_rules.py`: 1,200 made-up cases through Python's own functions
    (`health_score`, `StatusPage._health`, `App._compute_health`, `App._dash_record`,
    `AlertWatcher.check`), all identical. The alert cases raise every kind: CPU, memory, CPU and GPU
    heat, full drives.
- **Every page records its results** as the Python pages did (Cleanup, Updates, Startup, Drivers,
  Crashes), and the once-a-day quiet crash check runs at start, so the Orbit view's planets and the
  health score see the same numbers in both apps.

### The pages
- **Status:** eight cards (the sun turns in the Health card), live alerts listed on top, a history
  chart (Minute, Hour, Day), and the program table with name, CPU, memory, disk, GPU, threads and PID
  (the top 50, or all). Open file location and End task (asks first) are on each row's menu.
- **Orbit view** (the landing page, first in the sidebar), drawn in 3D:
  - the sky's stars bent round the hole (a thin lens);
  - the hole's shadow, photon ring and disc are found by following light back through its pull, so
    the disc's far side bends up over the top and its underside wraps below; the side coming
    towards us is brighter;
  - the six sections' planets go round it, in front and behind; a neglected area drifts out and
    dims, with its health as a ring;
  - pointing at a planet stops everything and grows its name, what it holds and how it's doing;
    clicking opens the section;
  - a planet drifting under a still pointer stops there too (Python waited for the mouse to move).
  - It costs about 0.2 ms of GPU time a frame at 1920 x 1200 on this PC.
- **Settings > Alerts:** the Python app's six rows (on, Windows notices, and the four thresholds).

### Checks
- **Tests:** 9 new, 73 in all, 0 failures: the health rules, the alerts (sustain, cooldown, clear),
  the saved results and their trend, the section health, the history by minute (saved and read
  back), the monitor's pure parts, and the Orbit picture (shadow dark, disc bright, planets drawn).
- **In the app on this PC:**
  - Status in both themes, Orbit view hover and click, every section and Settings;
  - all read-only: no power plan was changed and no task was ended.
- **Stability:** a launch loop (start, wait, close) runs clean, 5 of 5.

### Fixed along the way
- **Heap corruption on close:** the build hadn't recompiled the XAML compiler's generated code
  after the window's class grew, so that code made a smaller window object than the class needed.
  `build.ps1` now rebuilds the app project from clean when a `*.xaml.h` changes. The crash log also
  records heap corruption and fail-fast stops now, with the calls that led there
  (`Orbit.Tests --symbolize` names them from the build's .pdb).
- **`network()`** could walk an unfilled buffer when Windows refused the adapter list.

### Not done
- **AMD temperatures (ADLX)** were left out: this PC has no AMD graphics card to check them on.
  An AMD card shows its load (PDH) but no temperature or fan.
- **The health score** isn't shown on any design-three page. It's used by the scheduled check's
  notice, which comes in Phase 10.
