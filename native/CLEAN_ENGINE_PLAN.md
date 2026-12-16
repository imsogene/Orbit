# Cleanup engine 2: CCleaner-level coverage

Goal: Orbit's Cleanup covers what CCleaner's Custom Clean covers (Windows, browsers, apps, advanced),
plus Cookies to keep and Include / Exclude. Deliberately left out: saved passwords, network passwords
(Credential Manager), secure deletion and wiping free space (no real effect on SSDs, only wear).

CCleaner's own rule files and code are proprietary, so nothing is copied: every rule below is written
from where Windows and each app keep their data (Microsoft's documentation, the apps' own folders),
checked on this PC.

## How the engine works

A **category** (e.g. "Chrome · Internet history") is a list of **actions**, each of one kind:

| Kind | What it does | Examples |
|---|---|---|
| files | files under a folder matching a pattern, optionally recursive, optionally older than N days; folders it empties are removed | caches, logs, temp, chkdsk `FOUND.nnn` |
| sqlite | SQL on an app's database (Windows' own `winsqlite3`, no download), then the file stays valid | Chromium history / downloads / form data, Firefox history / cookies; "cookies to keep" |
| json | removes keys from a JSON settings file | Chromium's last download folder |
| registry | deletes values or subkeys, **backed up to a .reg file first** (Undo puts them back) | Run box history, recent documents, UserAssist |
| api | a Windows call | clipboard, DNS cache, event logs |
| shortcuts | `.lnk` files whose target is gone (never for network or removable targets) | Start menu, desktop |

Every category keeps the existing rules: links and junctions are never followed, nothing outside the
category's own folders is touched, locked files are skipped and counted, items of an app that is
running are left until it closes ("Close Chrome first"). The **Exclude** list is checked before every
delete; **Include** adds your own folders as categories.

The scan is read-only, as now: each category reports its files and sizes (and, for sqlite / registry,
how many rows or entries). Admin-only categories say so in the Debug (non-admin) build.

## Categories

Ticked by default (as CCleaner, safe for anyone) marked ✓.

**Browsers** (Chrome, Edge, Brave, Vivaldi, Opera, Opera GX: every profile; Firefox: every profile in
`profiles.ini`)
- Internet cache ✓ · Internet history ✓ · Download history ✓ · Cookies (honours Cookies to keep) ✓ ·
  Session (open tabs) · Saved form information · Last download location · Compact databases (VACUUM)

**Windows Explorer**
- Recent documents ✓ · Run box history ✓ · Other Explorer MRUs (typed paths, search box, Open / Save
  dialogs) · Thumbnail cache ✓ · Taskbar jump lists (warns: pinned jump-list items go too)

**System**
- Recycle Bin ✓ · Temporary files ✓ (24 h rule kept) · Clipboard ✓ · Memory dumps ✓ · Chkdsk file
  fragments ✓ · Windows log files ✓ · Windows error reporting ✓ · DNS cache ✓ · Font cache ·
  Broken Start menu shortcuts · Broken desktop shortcuts · Windows web cache (INetCache) ✓ ·
  DirectX shader cache ✓ · Delivery Optimization files ✓ · Windows Update downloads

**Apps** (shown only when installed)
- Office (file cache, recent files) · Adobe Acrobat / Reader cache · Adobe media cache · VLC recent
  media · Windows Media Player history · Spotify cache · Discord cache · Steam web cache and logs ·
  Teams cache · Zoom logs · Java cache · NVIDIA / AMD installer leftovers and shader caches ·
  Microsoft Store apps' web caches and temp · AI apps (ChatGPT, Claude) caches · Developer caches
  (existing) · Old installers, leftover folders, large unused files, duplicates (existing deep look)

**Advanced** (unticked by default)
- Windows event logs · Old Prefetch data (over 30 days) · Menu order cache · Tray notifications cache ·
  Window size / location cache · UserAssist history · Environment PATH entries that no longer exist
  (registry backup first) · IIS log files

## Options (their own file, `clean_options.json` beside the settings)

The Python app rewrites settings.json with only the keys it knows, so these live apart from it.
- **Cookies to keep**: the sites in your browsers' cookie databases, each with a keep switch; kept
  sites' cookies survive every cookie clean.
- **Include**: your folders (pattern, subfolders or not), each shown as its own category.
- **Exclude**: folders and files never touched by any category.

## Pages

- Cleanup's list gains section headings (Browsers, Windows, Apps, Advanced, Your folders); the rest of
  the page works as now (presets, filter, shield, Open location, asked before deleting for good).
- An Options button on the results opens Cookies to keep, Include and Exclude.
- Undo: registry categories can be undone (the .reg backup); files deleted for good can't, as in CCleaner.

## Testing (no real data touched)

- The engine reads every location through one place map; tests point it at a fake user in a temp
  folder (fake Chrome, Edge, Firefox profiles with real SQLite schemas, fake Explorer folders, fake
  shortcuts) and the registry rules at a test key under `HKCU\Software\OrbitTest`, never the real ones.
- One test per action kind and per category: what the scan reports, what a clean removes, what it must
  leave (bookmarks, kept cookies, excluded folders, locked files, links, other profiles).
- Clipboard, DNS, font cache and event logs aren't run by tests (they'd change your PC); their scan
  side is tested.
- In the app: scan on this PC, screenshots, nothing cleaned without your OK.

## Results (16 Dec 2026)

- Built as planned: `Orbit.Core/src/clean_engine.cpp` (places, options, the actions) and
  `clean_catalogue.cpp` (82 categories: 6 Chromium browsers and Firefox with 8 each, Windows Explorer 5,
  System 16, Apps 20, Advanced 8), plus the deeper look's 4 and Your folders. The Cleanup page lists them
  under headings, with an Options dialog (Cookies to keep, Your folders, Never touch).
- Changes from the plan, found on this PC:
  - Shader caches (DirectX, NVIDIA, AMD) start unticked: here they were 29 GB and 20 GB, and games
    stutter while rebuilding them. NVIDIA's used driver installers are their own (ticked) category.
  - Databases are read from a private temporary copy while scanning: with Chrome open, waiting on its
    locks made a scan take ~55 s; now every category scans in about 3.4 s together. Cleaning a database
    still needs its app closed.
  - Stop interrupts even a single big folder being measured.
- Tests: 11 engine tests on a fake user (real SQLite schemas, a test registry key, junctions, locked
  and old files, shortcuts); 37 tests pass. A first version of the tests wrote three test .reg backups
  and a test `clean_options.json` into the real settings folder (the environment variable was set the
  wrong way); those files were removed and the tests now check that everything lands in the sandbox.
- In the app on this PC: 100.5 GB and 7,152 entries found (6.1 GB ticked by default, 7.9 GB with
  Recommended), Stop, presets, filter, opening categories, the Options dialog and Ctrl+Z checked in a
  UI Automation run. Nothing was cleaned on the real PC.
