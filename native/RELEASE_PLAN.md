# Phase 10: background tasks, self-update and release, rebuilt better than the Python ones

These Python pieces were read:
- `pdu_autopilot.py`: the Autopilot task and its report;
- `CHECK_PLANS`, `set_check_schedule`, `check_schedule` and `Dashboard.check_all`: the automatic
  check, and its "check finished" notice with the health score;
- `fetch_latest_release`, `download_update`, `unpack_update`, `install_update` and
  `install_folder_update`: the self-update from GitHub, and the About card's update panel;
- `release.ps1`: publishing a version;
- `main()`: how `--autopilot` and `--scheduled-check` start the app.

Chosen (16 Dec 2026): the quiet update check, the code signing hook and the What's new card. Not
the Python bridge: copies of the Python app aren't moved over by their updater.

Kept on purpose, so a PC moving from the Python app loses nothing:
- the task folder `\PRO Driver Updater\`, the task names (`Autopilot`, `Scheduled check`) and the
  `plan:<key>` in their descriptions, so tasks the Python app made are found and kept;
- the plans: Autopilot on Sundays, Wednesdays or daily (when the PC is idle), and the check daily at
  9:00, 13:00 or 19:00, or Mondays at 9:00;
- what Autopilot cleans: temp files, error reports and the Chrome and Edge caches. It never touches
  the Recycle Bin, cookies or crash dumps, and installs app updates only when that's switched on
  (`autopilot_updates`);
- `autopilot.json` and its report, shown the next time Orbit opens;
- the repository `imsogene/ProDriverUpdater`, the `.sha256` beside each download, and checking the
  download before using it.

## 1. Background tasks
- **No PowerShell.** Tasks are made and read through Task Scheduler's own COM interface (the
  `orbit::tasks` code from Phase 5), not `Register-ScheduledTask`.
- **They run without a window.** Python opened the whole app hidden and drove its Dashboard. Here
  `--scheduled-check` runs the checks straight from the engines: drivers, app updates, startup apps
  and the Cleanup analysis. It records the results the way the pages do, computes the health score,
  and says what it found in a Windows notification. Then it exits.
- **Administrator rights:** the Release Orbit.exe asks for administrator. A task started with
  "limited" rights can't start it, so the tasks are registered to run with the highest rights the
  signed-in user has. No prompt appears, because Orbit registers them while it is already running as
  administrator.
- **If Orbit is open** when a task fires, the task leaves it alone, as Python did.
- **Moving from Python:** tasks the Python app made still point at Python. When Orbit starts, it
  re-points them to itself, keeping their plans.
- **Settings:** an "Automatic check" choice, an "Autopilot" choice and "Install app updates in
  Autopilot" (Python's Settings > General).

## 2. Self-update
- **Native:**
  - It asks GitHub for the latest release (WinHTTP).
  - It downloads `Orbit.zip`, checking that it is a zip, its size, and its SHA-256.
  - It unpacks the zip with Orbit's own zip reader, refusing any path that leaves the folder.
- **A small `OrbitUpdate.exe`:** a few hundred KB, with no WinUI, shipped beside Orbit.exe.
  - It waits for Orbit to close, moves the old files aside, and moves the new ones in, putting the
    old ones back if anything fails.
  - It then starts Orbit again and tidies up.
  - Python wrote a `.cmd` script each time. A separate exe is needed because the running Orbit locks
    its own DLLs.
- **Settings > About:** check, what's new (the release notes), download with progress, restart to
  update.

## 3. Release (`native/release.ps1`)
- Builds Release and runs the tests.
- Zips the folder as `Orbit.zip` and writes its `.sha256`.
- Tags `v<version>` from `kAppVersion` and publishes with `gh`, or opens GitHub's new-release page,
  as before.
- The same checks as before: no uncommitted changes, everything pushed, and the tag not already
  used.

## Extras to choose from
1. **A bridge for copies of the Python app.**
   - Python's updater only accepts a zip holding `Orbit.exe` and an `_internal` folder, or a single
     `Orbit.exe`.
   - So the release zip gets a small launcher `Orbit.exe` with the C++ app inside `_internal`.
   - The single-file asset becomes a small installer that fetches and unpacks the zip.
   - With this, everyone on the Python app moves to the C++ app through the update they already
     have.
2. **A quiet update check:** once a day when Orbit opens, a dot on Settings when a new version is
   out. Python only checked when asked.
3. **Code signing in `release.ps1`:** it signs `Orbit.exe` and `OrbitUpdate.exe` with `signtool`,
   if a code-signing certificate is installed (the Windows App SDK's DLLs are already signed by
   Microsoft). It skips this, saying so, when there isn't
   one. This helps with the antivirus false alarms.
4. **What's new after updating:** the first time a new version opens, a card with its release notes.

## Results (16 Dec 2026)

### Engines
- `Orbit.Core`:
  - `background.h/.cpp`: the two tasks' plans and XML, reading and setting them through Task
    Scheduler's COM interface, taking over the Python app's tasks, and Autopilot with its report;
  - `update.h/.cpp`: the latest release, its notes, version order, the checked download, the unpack;
  - `tasks::check_xml`: Task Scheduler reads a task's XML without registering it (for the tests).
- `OrbitUpdate` (new project, 1.7 MB, its own C runtime): waits for Orbit to close, moves the old
  files aside, copies the new ones in (or puts the old ones back), starts Orbit, tidies up, and
  writes what it did to `update.log`.
- `Orbit.App`:
  - `BackgroundRun.cpp`: `--scheduled-check` and `--autopilot` with no window. The check runs the
    Drivers, Updates, Startup and Cleanup scans through the pages' own code, records them, works out
    the health score, and shows "Orbit: check finished" from the tray icon for 15 seconds;
  - `SettingsExtras.cpp`: Settings > Background, Settings > Orbit updates, the quiet daily check with
    a dot on Settings, What's new, the Autopilot report, and taking over old tasks.
- **Taking over tasks:** only tasks that start Python (or the Python folder build, or a program
  that's gone). Never from a build in the source tree's `bin` folder, so testing here never moves
  them.
- `native/release.ps1`: Release build and tests, signing when a certificate is installed, the zip
  and its `.sha256`, the tag, and `gh release create` (or GitHub's page).

### Checks
- **Tests:** 5 new, 78 in all, 0 failures.
  - Every plan's task XML is accepted by Task Scheduler (nothing registered).
  - Schedules on a fake scheduler, including taking over a Python task and leaving another Orbit's
    alone.
  - Autopilot's report lines.
  - Versions, notes, a canned GitHub answer, refusing a download from elsewhere.
  - Unpacking a zip, and refusing one without Orbit.exe or with a path out of its folder.
- **Parity:** `tools/parity/check_update.py` runs 1,200 cases of `release_notes_lines` and `vkey`,
  all identical.
- **On this PC, read-only:**
  - GitHub's latest release (the Python app's 1.8.2) has no C++ zip and isn't newer, so nothing is
    offered.
  - The Autopilot dry run would free 1.1 GB and found 8 app updates, stability 64 and 6 healthy
    drives. It saved nothing.
  - The scheduled check without a window took 63 s and recorded every result (health 62), then
    closed.
  - Settings shows Background and Orbit updates, and "Check for updates" works.
- **OrbitUpdate** swapped a test copy of the app in a temp folder, started it, and left no `.old`
  files.
- **The release zip** (built as `release.ps1` builds it, not published) is 38 MB, and Orbit's
  unpacker reads it.
- **Stability:** the launch loop runs clean, 4 of 4.

### Not done here
- **No release was published, and no task was set on this PC:** those are yours to do.
- **Code signing** only runs when a certificate is installed; none is installed here.
- **A real update end to end** (GitHub, the download, the swap) waits for the first published C++
  release.
