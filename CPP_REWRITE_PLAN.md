# Orbit in C++ and WinUI 3: the rewrite plan

Decided on 16 Dec 2026:
- **Rollout:** page by page. The Python app (2.0, commit 336deff) stays the version you ship until the C++
  app matches it.
- **Packaging:** an unpackaged `Orbit.exe` with the Windows App SDK bundled beside it, running as administrator.
- **Toolchain:** Visual Studio Community 2026 with the C++ desktop and WinUI workloads.

## What gets rewritten (about 42,000 lines of Python)

| Python | Becomes | What it does |
|---|---|---|
| `pdu_core.py` (5.1k) | `Orbit.Core` (C++20 static library, no UI) | drivers, winget, cleanup, junk, uninstall + leftovers, startup apps, history/undo, settings, schedules, maintenance |
| `pdu_insights.py`, `pdu_autopilot.py`, `pdu_move.py` | `Orbit.Core` | crashes, boot, privacy, health; Autopilot; Move to a new PC |
| `pdu_registry.py` (1.2k) | `Orbit.Core` | registry scan, backup, fix, roll back |
| `driver_updater.py` (35k) | `Orbit.App` (WinUI 3, C++/WinRT, XAML) | the window, every page, tray, palette, tooltips, undo toast |
| GDI+ drawn planets, `pdu_maps.py`, `pdu_art.py` | `Orbit.Render` (Direct3D 11 in a `SwapChainPanel`) | **real 3D planets** |

## How it's built

```
native/
  Orbit.sln
  Orbit.Core/     C++20 library: every scan and action, no UI. Unit-tested.
  Orbit.Render/   Direct3D 11 planet renderer with HLSL shaders
  Orbit.App/      WinUI 3 app (unpackaged, self-contained, requireAdministrator manifest)
  Orbit.Tests/    unit tests + parity tests against the Python version
  assets/maps/    planet textures (from webui/maps, the same NASA/JPL sources)
  build.ps1       one command builds and tests everything from the command line
```

- **Native Windows APIs instead of PowerShell where Windows has one.** Event logs through `EvtQuery`
  (crashes, boot), Task Scheduler through `ITaskService` (Autopilot, shutdown, startup delays, checks), the
  registry directly, devices and drivers through SetupAPI/CfgMgr32 and WMI over COM, driver updates through the
  Windows Update Agent, the Recycle Bin through `SHQueryRecycleBin`/`IFileOperation`, downloads through WinHTTP.
  This is where most of the speed comes from. Today each PowerShell call costs 0.3–1 s just to start.
  winget stays a separate program (it has no supported C++ API for installs), and its table output is parsed.
- **Scans run on background threads** (`std::jthread` / WinRT async) and stream results to the page, so the
  UI thread only lays out and animates.
- **Same data on disk:** `%APPDATA%\ProDriverUpdater\settings.json`, `history.json`, `Backups\`, and the
  Task Scheduler folder `\PRO Driver Updater\` keep their names and formats. Someone moving from the Python
  app keeps their settings, history, undo, schedules and Autopilot.

## The 3D planets (Orbit.Render)

- A sphere mesh lit by a light source (the sun's direction), using the equirectangular texture maps already in
  `webui/maps` (NASA/JPL), at up to 4K where the source has it.
- Shaders: day/night terminator, specular glint on oceans (Earth's specular map), normal mapping (Earth's
  normal map), night lights on the dark side, a separate cloud layer that drifts, and an atmosphere rim glow
  (Fresnel) per planet (Earth blue, Venus amber, Mars thin red, gas giants soft).
- Saturn's rings from `saturn_ring_alpha_2k.png` as a lit, see-through disc that casts its shadow on the
  planet and is shadowed by it. The Sun is self-lit with a corona and limb darkening. The black hole is drawn
  with a lensing shader (bent starfield and a glowing disc). Starfield in the background.
- Spin, tilt, the zoom into the moon on Shutdown, dimming and fades are camera and shader parameters, so they
  stay smooth at the screen's refresh rate (60/120/144 Hz). 4× MSAA plus mipmapped textures keep edges sharp.
- When Windows animations are off, planets render once, still.
- If Direct3D can't start (very old GPU or a remote session), it falls back to the WARP software renderer. The
  planets still show, just slower.

## The look (WinUI 3)

- Fluent design: Mica window, `NavigationView` sidebar with the same sections (Clean, Apps, Drivers, Optimize,
  Insights, Status), the section's planet behind each page, light/dark following Windows, accent colours.
- Kept from 2.0: tooltips on every button, animated icons (spin on refresh, turn on close), a close button
  on every results page, the undo toast plus Ctrl+Z, Ctrl+K palette, Orbit menu, Registry summary sidebar,
  the poem after arming Shutdown, the Orbit view.

## Phases (each one ends built, run, screenshotted, and checked before the next starts)

| # | Phase | Done when |
|---|---|---|
| 0 ✅ | Toolchain and empty app (commit d571dc4) | `build.ps1` builds a WinUI 3 window that runs as admin; a test project runs |
| 1 ✅ | Core foundations | settings/history read and written exactly like Python (round-trip tests on your real files, copied); crash log; command runner; winget table parser |
| 2 ✅ | **3D planet renderer** (Orbit.Render; done before phase 1) | every planet and moon renders in a test window at the screen's refresh rate; screenshots sent to you before going on |
| 3 ✅ | App shell | window, sidebar, theme, palette, tooltips, undo toast, tray icon, single instance, Settings, About |
| 4 ✅ | Clean | Cleanup, Purge, Installers |
| 5 ✅ | Apps | Uninstaller (+ leftovers), Updates (programs, Python, Node, .NET, VC++), Startup, Move |
| 6 ✅ | Drivers | scan, Intel/NVIDIA/AMD, Windows Update drivers, backup, roll back, restore points |
| 7 ✅ | Optimize | Analyze, Registry, Maintenance, Shutdown Scheduler |
| 8 ✅ | Insights | Crashes, Boot, Privacy, Health |
| 9 ✅ | Status and the rest | Monitor (live graphs, temperatures), dashboard, health score, alerts, Orbit view, Welcome |
| 10 ✅ | Background and release | `--autopilot`, `--scheduled-check`, self-update from GitHub, `release.ps1`; switch over |

## How mistakes are caught

- **Parity tests:** for every scan, the C++ code and the Python code run on the same input (saved winget
  output, saved event logs, a scratch folder of junk, a copied registry hive, saved settings), and the results
  must match. A difference is a bug in one of them, and it's investigated before moving on.
- **Nothing real gets changed by a test:** no shutdowns, installs, updates, registry fixes or profile
  changes. Those calls are faked in tests, as they are today.
- Every phase: warnings-as-errors build (`/W4 /WX`), the unit tests, a run of the app, screenshots in dark
  and light at 100% and 150% scaling, and a frame-time check on the planets.
- Destructive actions (registry fix, uninstall, driver install, delete) keep the same backups, Recycle Bin and
  undo as 2.0, and are ported line by line from the Python code.

## Phase 2 results (16 Dec 2026)

- `Orbit.Render`: Direct3D 11, every planet and moon of the Python app (16), drawn as a lit 3D sphere
  (256 x 128 mesh, 4x MSAA, mipmapped anisotropic maps, seam-free sampling). Earth has relief, ocean
  glint, drifting clouds and city lights; Saturn's rings are a see-through disc with shadows both
  ways; the Sun glows with limb darkening and a corona. The light, tilt, spin speed and atmosphere
  colours are the Python app's.
- GPU time per frame at 1920 x 1200 (Release, this PC): 0.5 to 0.9 ms. A 120 Hz frame is 8.3 ms.
- `Orbit.App` shows it in a SwapChainPanel drawn by its own thread at the screen's refresh rate;
  it pauses while minimised (about 1% CPU) and draws one still frame when Windows animations are off.
- `native/tools/prepare_maps.py` makes `native/assets/maps` from `webui/maps` at the sources' full
  resolution, with the Python bake tools' corrections.
- Not done yet (later phases): recovering if the graphics driver resets (drawing stops and the
  reason is kept, the app keeps running); the black hole for the Orbit view; the zoom into the Moon
  on Shutdown.

## Phase 1 results (16 Dec 2026)

- `Orbit.Core`: settings (load/save), activity history, crash log + crash handlers, running programs
  (`run_cmd`, `list2cmdline`, output decoding), winget table parsing, version keys, `make_row`.
- Text is handled exactly as Python 3.14 does: lengths in code points, Python's Unicode whitespace,
  line breaks and digits (tables generated from Python itself: `tools/parity/gen_unicode_tables.py`),
  UTF-8 errors replaced the same way, Python's `str()`, `repr()` and float formatting, and JSON
  written byte for byte as `json.dumps` writes it. JSON: nlohmann/json 3.11.3 (`third_party`).
- **Parity:** `tools/parity/gen_parity.py` runs the Python app's own functions on hand-picked edge
  cases and thousands of seeded random ones; the C++ results must be identical (values, types, key
  order, text). 14,682 cases, 0 differences. `build.ps1` regenerates them when `pdu_core.py` changes.
- **Live check** (`tools/parity/check_live.py`, read only): on this PC's own settings.json,
  history.json, `winget upgrade` and `winget list` (792 rows), the port and Python give identical results.
- Known differences, on purpose: a `check_plan` that is a list or object crashes Python's
  load_settings, the port ignores it; NaN/Infinity values and integers past 64 bits aren't kept
  inside "ignore" values or history undo data; JSON text with lone surrogate escapes is read as
  unreadable (defaults), where Python accepts it.

## Phase 3 results (16 Dec 2026)

- The shell: sidebar sections (Clean, Apps, Drivers, Optimize, Insights, Status) with Fluent icons and
  tooltips, each section's pages as tabs (the last one used is remembered), Settings, and About.
- Every page shows its own 3D planet, heading, description, start button and poem: all ported word for
  word from the Python app (`Orbit.App/ShellData.h`). The start buttons are greyed out with a tooltip
  until each page's tools are ported (phases 4 to 9).
- The section colours (Python's SECTION_TINTS, dark and light) fill the window and fade between
  sections; Settings is dark on near-black, as in the Python app. The planet renderer paints the page
  colour itself (WinUI shows a SwapChainPanel's see-through parts over the window's plain backdrop).
- Appearance (Match Windows / Dark / Light), Minimise to the notification area, Keep screen on: the
  settings file is written exactly as the Python app writes it.
- Ctrl+K search: every page and action, matching every word typed (the Python palette's rule, plus
  planet names).
- Tray icon (Open Orbit, Quit), hide to the notification area when minimised, single instance (a second
  launch brings the first forward), crash log for uncaught errors.
- Checked by a UI Automation script in both themes and a narrow window, with a throwaway settings file.
- Not done yet (later phases): the undo toast and Ctrl+Z (with the first page that changes something,
  phase 4); "Check everything now" in the tray menu (phase 9); the Orbit view and Welcome (phase 9).

## Phase 4 results (16 Dec 2026)

- The engine is a line-by-line port (`cleaner`, `junk`, `purge`, `programs`, `fs`), checked against
  the Python app by `tools/parity/check_clean.py`: a fake PC in a temp folder (sparse large files,
  junctions, locked and read-only files, zips), each side's scan, delete and Recycle Bin round trip
  compared: 20 of 20 identical, plus 3,123 path calls and the real registry's programs.
- The pages are a better version rather than a copy of the Python screens: one results list for all
  three tools (WinUI ListView, virtualised, keeps its place when categories open), tick boxes on whole
  categories, projects and folders, quick choices (Recommended / All / None, Older than a week), a
  filter box, Open location on every item, the shield to protect a Cleanup item, live progress with
  what's found so far, and Stop.
- Anything deleted for good is asked about first, listing each category and its size (cookies warn
  that you'll be signed out). Recycling isn't asked about: it can be undone.
- Undo: the bar at the bottom after a change (Undo, 7 seconds, stays while pointed at) and Ctrl+Z
  (newest change, asked first), restoring from the Recycle Bin; history is shared with the Python app.
- Checked by a UI Automation script in both themes with a throwaway settings and history folder:
  every scan, Stop, the presets, the filter and Ctrl+Z. Clean, Delete and Move weren't pressed on the
  real PC; the delete and restore code they run is what the parity check covers.

## Phase 5 results (16 Dec 2026)

- Each engine was improved before its page was built (see `native/APPS_ENGINE_PLAN.md`).
- **Uninstaller:** Store apps listed; sizes measured; an uninstaller and all its helpers waited for
  through a Job object; leftover services and scheduled tasks found too.
- **Startup:** native signature checks (9x faster); Store-app tasks; sign-in scheduled tasks shown;
  Task Scheduler through COM; remove an entry with Undo.
- **Updates:** Python, Node.js, .NET and VC++ found without launching anything.
- **Move:** same `.orbit` file as the Python app.
- **winget's COM API was tried and refused:** it needs package identity, which an unpackaged exe
  doesn't have. winget stays the command line.
- **Checks:** leftovers, name rules and startup impact match Python exactly; the real PC's
  startup and update lists match row for row; 47 tests pass; every page was scanned on this PC in
  both themes.
- **Not yet run for real:** uninstall, update, startup changes and Move installs.

## Phase 6 results (16 Dec 2026)

- The engine was improved before the page was built (see `native/DRIVERS_ENGINE_PLAN.md`). Extras
  chosen: devices with a problem, and hiding an update.
- **No PowerShell:**
  - devices come from SetupAPI: the same 251 devices as Python on this PC, in 0.3 s instead of 2.6 s;
  - Windows Update goes through its COM interfaces;
  - restore points go through WMI.
- **Windows Update:** Stop really stops the search; per-driver download and install progress; updates
  matched to devices by hardware ID.
- **The makers:** Intel, NVIDIA and AMD are asked while Windows Update searches. A small zip reader
  replaces Python's `zipfile`. Every maker's download must be signed by that maker (Python didn't
  check the Intel Wi-Fi package's signature).
- **Undo:** History can roll back replaced drivers and offer hidden updates again.
- **Checks:**
  - Intel's catalog rules, device finding, version numbers and kinds match Python exactly on
    Intel's real catalog;
  - 53 tests pass;
  - the page was scanned on this PC in both themes.
- **Not yet run for real:** a driver install, a restore point, a backup, a roll back, hiding an
  update. This PC had no driver updates to offer.

## Phase 7 results (16 Dec 2026)

- The engines were improved before the pages were built (see `native/OPTIMIZE_ENGINE_PLAN.md`).
  Extras chosen: a fast MFT drive scan, a registry ignore list, and three more maintenance jobs.
- **Analyze:** reads all of C: in 3 s (Release; Python: 14 s). Hard links count once. Folders are
  shown as a tree, with the largest files on the drive and the kinds of file.
- **Registry:** all 225 findings on this PC are identical to Python's, and so is the report. Fixing
  keeps Python's verify-and-roll-back method; registry transactions don't work on this PC.
- **Maintenance and Shutdown:** no PowerShell. Explorer restarts through the Restart Manager, only
  SSDs are trimmed, sfc and DISM show progress, and sleep runs through a Task Scheduler task.
- **Checks:** 59 tests pass; all four pages were scanned on this PC in both themes.
- **Not yet run for real:** the MFT reader (needs administrator rights), Recycle, Fix, maintenance
  jobs, and arming a shutdown.

## Phase 8 results (16 Dec 2026)

- The engines were improved before the pages were built (see `native/INSIGHTS_ENGINE_PLAN.md`).
  Extras chosen: what caused each blue screen, the stability timeline, and the live privacy alert.
- **No PowerShell.** Crashes read in 0.1 s (Python: 1.4 s), privacy in 0.1 s (Python: up to 20 s).
- **Parity:** crashes, boot, privacy and drives are all identical to Python on this PC.
- **The extras:** a dump reader that names the driver each blue screen stopped in; Windows' own
  Reliability Monitor index, by week; and a live camera and microphone alert from the tray icon.
- **Checks:** 64 tests pass; all four pages were checked on this PC in both themes.
- **Not yet run for real:** the dump reader, boot timings and drive wear (they need administrator
  rights).

## Phase 9 results (16 Dec 2026)

- The engines were improved before the pages were built (see `native/STATUS_ENGINE_PLAN.md`).
  Extras chosen: graphics card temperature and fan, the 24-hour history, more program columns, and
  gravitational lensing.
- **No PowerShell, `powercfg` or `nvidia-smi`:** the system summary takes 9 ms (Python: seconds).
- **Parity:** the system summary and power plans are identical on this PC. 1,200 made-up cases of
  the health score, the live score, the section health, the saved results and the alerts are all
  identical to Python.
- **Status:** eight cards with the sun in the Health card, the alerts, a Minute / Hour / Day history,
  and the program table with disk and GPU columns.
- **Orbit view:** the landing page, in 3D. The hole's disc and shadow are found by following light
  back through its pull, the stars are bent round it, and the six planets go round in front and
  behind.
- **Settings > Alerts** is back.
- **Checks:** 73 tests pass; this PC checked read-only in both themes.
- **Fixed:** a heap corruption from stale XAML-generated code (`build.ps1` now rebuilds when a window
  header changes).
- **Not done:** AMD temperatures (no AMD card here to check them on). The Dashboard isn't part of
  design three; its health score feeds the scheduled check in Phase 10.

## Phase 10 results (16 Dec 2026)

- **Extras chosen:** the quiet update check, code signing in `release.ps1`, and What's new. Not the
  Python bridge, so copies of the Python app don't move over through their own updater.
- **The automatic check and Autopilot:**
  - They use the Python app's task folder, names and plans, made through Task Scheduler's COM
    interface with no PowerShell.
  - The check runs with no window, using the pages' own scans, and ends with a notice. On this PC it
    took 63 s.
  - The Python app's tasks are taken over by the installed Orbit.
- **Self-update:**
  - From GitHub releases (`Orbit-win-x64.zip` plus `.sha256`), checked before use, and swapped in by
    the new `OrbitUpdate.exe`.
  - A daily quiet check puts a dot on Settings when a new version is out, and What's new shows once
    after an update.
- **Release:** `native/release.ps1` builds, tests, signs (when it can), zips (38 MB), tags and
  publishes.
- **Checks:**
  - 78 tests pass; the notes and version parity is identical.
  - A test copy updated itself through `OrbitUpdate.exe`.
  - Everything was read-only on this PC: nothing was published, no task was set, nothing was
    cleaned.

## After Phase 10: graphics resets and the Moon stage (17 Dec 2026)

- **Graphics resets:** if the graphics device is lost (a driver reset or update, the GPU removed),
  the planets no longer stop for good. The render thread stops and the window makes a new device,
  swap chain and thread with the same planet, placement and colours. It tries up to 10 times,
  1.5 s apart, and gives up after 5 losses in a minute.
  - Checked with a Debug-only test switch (`ORBIT_TEST_GPU_LOSS`). The debug log showed the loss
    and the restart 90 ms apart, and the planets kept moving. A real driver reset (`dxcap
    -forcetdr`) was not forced, because it resets the GPU for the whole PC.
- **The Shutdown page's Moon stage (from the Python app):**
  - Armed, the Moon moves to the middle of the page and grows. The page text, the tab bar and the
    sidebar fade away; they come back while the pointer is over them or the search box has focus.
    Under the Moon are "Your PC will shut down in", a red countdown (the last minute pulses) and
    Disarm.
  - Left alone for 5 s (or just armed), the Moon dims towards the page colour and the poem for what
    is scheduled fades in over it, word by word. Any input brightens it again.
  - Arm and Disarm now go back to the Moon page, so the stage shows straight after arming.
  - Not brought over: the half-moon shadow and the rolling digits.
  - Checked in both themes with throwaway settings and a Debug-only fake power system
    (`ORBIT_TEST_FAKE_POWER`), so nothing was armed in Windows. Arm was pressed only after the fake
    was proven in use.
- **Checks:** 78 tests pass; Debug and Release build.

## Known trade-offs

- The download gets bigger. Measured after phase 2: the Release folder is 147 MB on disk, of which
  about 13 MB is the planet textures (JPG/PNG) and the rest is the self-contained Windows App SDK
  runtime. It compresses well in a zip, but it's larger than the Python exe.
- Native code is less often flagged by antivirus than PyInstaller builds, but an unsigned exe can still
  trigger SmartScreen. Code signing is still the real fix.
