# Orbit (C++ / WinUI 3)

The native rewrite of Orbit. The plan and its phases are in [../CPP_REWRITE_PLAN.md](../CPP_REWRITE_PLAN.md).

## Build

```powershell
.\build.ps1                  # Debug build + tests
.\build.ps1 -Config Release  # Release build + tests
```

`build.ps1` downloads `nuget.exe` and the NuGet packages listed in `packages.config` the first time
(about 850 MB into `packages\`, which isn't committed), then builds `Orbit.sln` with Visual Studio
2026's MSBuild and runs the tests. The app ends up in `bin\x64\<Config>\Orbit.App\Orbit.exe`, with the
Windows App SDK files beside it (unpackaged and self-contained: copy the whole folder).

Needs Visual Studio 2026 with **Desktop development with C++** and **WinUI application development**
(including "C++ WinUI app development tools").

## Projects

| Project | What it is |
|---|---|
| `Orbit.Core` | static library: every scan and action, no UI |
| `Orbit.Tests` | console test runner (exit code = number of failures): unit tests, renderer tests, and Python-parity tests |
| `Orbit.Render` | Direct3D 11 renderer: the 3D planets (HLSL shaders compiled at build time) |
| `Orbit.App` | the WinUI 3 window (C++/WinRT) |

The planet textures are in `assets/maps` (made by `py -3.14 tools/prepare_maps.py` from `../webui/maps`;
credits in `../webui/maps/README.txt`). They're copied to `Assets\Maps` next to `Orbit.exe`.

**Python parity.** `Orbit.Tests/parity/cases.json` (not committed) holds inputs and the Python app's
own results for them; `build.ps1` regenerates it with `py -3.14 tools/parity/gen_parity.py` when
missing or when `pdu_core.py` or the generator changed. `py -3.14 tools/parity/check_live.py` compares
the two on this PC's real settings, history and winget output (read only).

Set `ORBIT_RENDER_OUT` to a folder before running the tests to save a picture of every planet there
and print the GPU time per frame.

## Run level

- **Release** `Orbit.exe` requires administrator (`uac_admin.manifest`), like the Python app.
- **Debug** runs as the user (`uac_user.manifest`), so it can be started and tested without an admin prompt.

## Third-party code

- nlohmann/json 3.11.3 (`third_party/nlohmann/json.hpp`, MIT licence in `LICENSE.MIT`), from the
  project's GitHub release; SHA-256 `9bea4c8066ef4a1c206b2be5a36302f8926f7fdc6087af5d20b417d0cf103ea6`.

## Package versions

Windows App SDK 2.7.0 (by component: Base, Foundation, InteractiveExperiences, WinUI, DWrite, Runtime),
C++/WinRT 3.0.260818.1, Windows SDK Build Tools 10.0.28000.2957, WIL 1.0.260126.7, WebView2
1.0.3719.77. To change a version, update `packages.config`, `build\WinAppSDK.props` and
`build\WinAppSDK.targets` together.
