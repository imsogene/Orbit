# Phase 7: the Optimize engines, rebuilt better than the Python ones

The Python app's Optimize tools were read: Analyze (`pdu_core.analyze_tree`, `AnalyzeTab`), the
registry cleaner (`pdu_registry.py`, 1,164 lines, 15 rules), Maintenance (`pdu_core.maint_*`,
`MAINTENANCE`) and the Shutdown Scheduler (`schedule_power` &c in `driver_updater.py`). Each tool below
lists what Python does, what's weak about it, and what the C++ engine does instead.

Chosen (16 Dec 2026): the fast MFT drive scan, the registry ignore list, and more maintenance jobs.
Not chosen: the shutdown warning and idle trigger.

Kept on purpose, so a PC moving from the Python app loses nothing:
- the registry rules, and their "never offered" safety list (parity-tested on this PC's real
  registry, read-only);
- the registry backup and report files in `Backups\Registry` (`Registry-*.reg`, `Report-*.txt`,
  `Scan-*.txt`, newest 20 kept), and their history entries and undo;
- the Task Scheduler folder `\PRO Driver Updater\` and its task name "Scheduled power action";
- the same seven maintenance jobs, with the same names.

## Common to all four

- **No PowerShell.** Python starts PowerShell for TRIM, the search index, and sleep and hibernate
  timers. The C++ engines call Windows directly.
- Scans and jobs run on worker threads with Stop. Each job reports its own result as it finishes.
- Tests run on fakes: a temp folder tree, a test registry key, a fake service and power layer. They
  never delete a real key, stop a service, shut down or put the PC to sleep.

## 1. Analyze (where the space went)

| Python | C++ |
|---|---|
| `os.scandir`, one folder at a time on one thread | **Several threads** walk the drive at once (`FindFirstFileEx` with large fetch, basic info) |
| Sizes as files report them; hard links counted every time (WinSxS looks far bigger than it is) | **Size on disk** too (compressed and sparse files, cluster rounding), and **hard links counted once**, so the total matches the drive's used space |
| A folder list, biggest first, and each folder's 40 largest files | The same, plus a **largest files on the drive** view and a **file types** summary (videos, games, archives…) |
| Folders or files go to the Recycle Bin (never Windows' own) | Same rules, with Undo |

## 2. Registry cleaner

| Python | C++ |
|---|---|
| 15 rules, each finding only entries whose target is certainly missing | **The same rules and safety list**, ported and parity-tested on this PC's real registry (read-only) |
| `reg export` once per key (a process each) to back up | Keys exported natively into the same `.reg` format (no process per key) |
| Deleting a group one change at a time, then `reg import` to roll back when one fails | Kept. A registry transaction (`RegOpenKeyTransacted`) was tried first, but on this Windows 11 PC the user's hive refuses transactions ("transaction support … is not started"); Microsoft has deprecated the feature |
| Services removed with `sc.exe delete` | `DeleteService` through the Service Control Manager |
| Single-threaded scan | Rules scanned in parallel; the file checks (the slow part) cached |

## 3. Maintenance

| Job | Python | C++ |
|---|---|---|
| Refresh the DNS cache | `ipconfig /flushdns` | `DnsFlushResolverCache` |
| Refresh thumbnails | Deletes `thumbcache_*.db` | Same; the size freed is reported |
| Rebuild the icon cache | `ie4uinit -show` | Same, plus Explorer told to refresh (`SHChangeNotify`) |
| Restart Explorer | `taskkill /f`, which closes every folder window | The **Restart Manager** closes Explorer politely and **reopens the folder windows** afterwards |
| Rebuild the search index | PowerShell: stop the service, set a flag, start it | The service APIs and the registry directly |
| Optimize drives (TRIM) | PowerShell `Optimize-Volume` on every fixed drive | Only on **SSDs** (found by asking each drive whether it has a seek penalty), through Windows' own `defrag /L`, with each drive's result |
| Check system files | `sfc /verifyonly`, with no progress for minutes | The same check, with **its percentage shown** as it runs |

## 4. Shutdown Scheduler

| Python | C++ |
|---|---|
| Shut down / restart through `shutdown.exe /t` | `InitiateShutdownW` with a timer (the same Windows timer); `AbortSystemShutdownW` to cancel |
| Sleep through a task that starts PowerShell | A Task Scheduler task (through COM) that starts Orbit itself with `--power sleep`, which calls `SetSuspendState` |
| "Is hibernation on?" by reading `powercfg /a`'s English text (wrong on other languages) | `GetPwrCapabilities` (any language) |
| Needs the app only to arm it; Windows does the rest | Same |

## Extras to choose from

1. **Fast whole-drive scan for Analyze:** read the NTFS Master File Table directly, as WizTree does,
   when Orbit runs as administrator: a full drive in seconds instead of minutes. It falls back to
   the normal walk on other drives or without admin.
2. **Registry: "never offer this again":** right-click a finding to ignore it in later scans, with
   a list to un-ignore.
3. **More maintenance jobs:**
   - Windows component store clean-up (what Disk Cleanup's "Windows Update Cleanup" does,
     through DISM);
   - reset the network stack (Winsock and TCP/IP, a fix for broken connections; needs a restart);
   - clear the standby memory list.
4. **Shutdown extras:**
   - a warning 5 minutes before, with Snooze and Cancel;
   - "when the PC is idle" (no input, low CPU and network for N minutes) as well as "at a time".

## Results (16 Dec 2026)

### Engines
- `Orbit.Core`:
  - `analyze.h/.cpp`: the multi-threaded walk, the MFT reader;
  - `registry_clean.h/.cpp`: the 15 rules, native `.reg` backups, fixing;
  - `maintenance.h/.cpp`: ten jobs;
  - `power.h/.cpp`: the timer, the sleep and hibernate task, and `Orbit.exe --power sleep`.
- **Analyze:**
  - All of C: (1.42 M files, 189 k folders) takes **3 s in a Release build; Python takes 14 s**.
  - 60,324 hard links (14.6 GB) are counted once. Python counted them twice: its total equals the
    C++ total plus those 14.6 GB, to the byte.
  - Folders are shown as a tree, with the largest files on the drive and the kinds of file.
- **Registry:** **all 225 findings on this PC are identical to Python**, field by field and in order
  (`tools/parity/check_registry.py`), and so is the scan report, line by line.
  - Registry transactions turned out not to work on this PC's user hive, so fixing keeps Python's
    method: verify each change, and put a failed group's finished part back from the backup.
  - The backup is written natively; a test proves every value type comes back exactly.
- **Maintenance:**
  - no PowerShell;
  - Explorer is restarted through the Restart Manager;
  - only SSDs are trimmed, found by asking each drive for its seek penalty;
  - sfc and DISM show their percentage;
  - plus the three chosen jobs.
- **Shutdown:** `InitiateShutdownW` / `AbortSystemShutdownW`; sleep and hibernate through a Task
  Scheduler task; hibernation found with `GetPwrCapabilities`.

### Checks
- **Tests:** 6 new, 59 in all, 0 failures. They cover:
  - a temp tree with a hard link and a junction;
  - a hand-built MFT record, including a torn one;
  - registry fixes on a test key, including a key locked against deletion, whose group is put back
    from the backup;
  - a temp thumbnail folder with a file in use;
  - a fake power layer.
- **The pages:** all four were scanned on this PC in both themes, read-only. Nothing was recycled,
  fixed, run or armed.

### Not done on real data
- **The MFT reader** needs administrator rights, so it has only been tested on a hand-built record.
- **No real Recycle, Fix, Run or Arm** was done. That leaves these unseen on this PC:
  - whether the Restart Manager brings folder windows back;
  - TRIM, sfc, DISM, the network reset and clearing standby memory;
  - the sleep task.
- **Memory:** with all of C: loaded, the app uses about 500 MB, up from about 175 MB. Making the
  tree smaller is left for later.
