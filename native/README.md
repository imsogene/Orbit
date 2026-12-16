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
| `Orbit.Tests` | console test runner for Orbit.Core (exit code = number of failures) |
| `Orbit.App` | the WinUI 3 window (C++/WinRT) |

## Run level

- **Release** `Orbit.exe` requires administrator (`uac_admin.manifest`), like the Python app.
- **Debug** runs as the user (`uac_user.manifest`), so it can be started and tested without an admin prompt.

## Package versions

Windows App SDK 2.7.0 (by component: Base, Foundation, InteractiveExperiences, WinUI, DWrite, Runtime),
C++/WinRT 3.0.260818.1, Windows SDK Build Tools 10.0.28000.2957, WIL 1.0.260126.7, WebView2
1.0.3719.77. To change a version, update `packages.config`, `build\WinAppSDK.props` and
`build\WinAppSDK.targets` together.
