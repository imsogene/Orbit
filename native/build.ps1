# Builds and tests the native Orbit (C++ / WinUI 3).
#   .\build.ps1                  Debug build + tests
#   .\build.ps1 -Config Release  Release build (Orbit.exe requires administrator) + tests
#   .\build.ps1 -NoTests         skip the tests
param(
    [ValidateSet('Debug', 'Release')] [string] $Config = 'Debug',
    [switch] $NoTests
)
$ErrorActionPreference = 'Stop'
Set-Location $PSScriptRoot

# 1. NuGet packages (exact versions from packages.config) into packages\
$nuget = Join-Path $PSScriptRoot 'tools\nuget.exe'
if (-not (Test-Path $nuget)) {
    New-Item -ItemType Directory -Force (Split-Path $nuget) | Out-Null
    Invoke-WebRequest 'https://dist.nuget.org/win-x86-commandline/v6.14.0/nuget.exe' -OutFile $nuget
}
& $nuget restore packages.config -PackagesDirectory packages -NonInteractive -Verbosity quiet
if ($LASTEXITCODE -ne 0) { throw 'NuGet restore failed' }

# 1b. The Python-parity cases (made by the Python app's own code: tools\parity\gen_parity.py), when
#     missing or older than the generator or pdu_core.py. Needs Python 3.14 (py -3.14).
$cases = Join-Path $PSScriptRoot 'Orbit.Tests\parity\cases.json'
$sources = @((Join-Path $PSScriptRoot 'tools\parity\gen_parity.py'), (Join-Path $PSScriptRoot '..\pdu_core.py'))
$stale = -not (Test-Path $cases)
if (-not $stale) {
    $made = (Get-Item $cases).LastWriteTimeUtc
    $stale = ($sources | Where-Object { (Get-Item $_).LastWriteTimeUtc -gt $made }).Count -gt 0
}
if ($stale -and -not $NoTests) {
    Write-Host 'Generating the Python parity cases...'
    & py -3.14 (Join-Path $PSScriptRoot 'tools\parity\gen_parity.py')
    if ($LASTEXITCODE -ne 0) { throw 'gen_parity.py failed (is Python 3.14 installed?)' }
}

# 2. MSBuild from Visual Studio 2026
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$msbuild = & $vswhere -latest -products * -requires Microsoft.Component.MSBuild -find 'MSBuild\**\Bin\MSBuild.exe' | Select-Object -First 1
if (-not $msbuild) { throw 'MSBuild not found. Install Visual Studio 2026 with the C++ WinUI workload.' }

# This PC has an unstable CPU core (logical CPUs 4-5): on its 32-thread CPU, keep this script and the
# compilers it starts (they inherit the setting) off those two CPUs.
if ([Environment]::ProcessorCount -eq 32) {
    try { [System.Diagnostics.Process]::GetCurrentProcess().ProcessorAffinity = [IntPtr][long]4294967247 } catch {}
}
# The XAML compiler's generated code (which creates the windows) isn't always rebuilt when a
# window's class header changes; a stale copy allocates the old, smaller object and the program
# corrupts its heap. So when any *.xaml.h is newer than the last Orbit.exe, the app's objects go.
$exeBuilt = "bin\x64\$Config\Orbit.App\Orbit.exe"
if (Test-Path $exeBuilt) {
    $builtAt = (Get-Item $exeBuilt).LastWriteTimeUtc
    if ((Get-ChildItem 'Orbit.App\*.xaml.h' | Where-Object { $_.LastWriteTimeUtc -gt $builtAt }).Count -gt 0) {
        Write-Host 'A window header changed: rebuilding the app project from clean.'
        Remove-Item -Recurse -Force "obj\x64\$Config\Orbit.App" -ErrorAction SilentlyContinue
    }
}
& $msbuild Orbit.sln "-p:Configuration=$Config" -p:Platform=x64 -m -nologo -v:minimal
if ($LASTEXITCODE -ne 0) { throw "Build failed (MSBuild exit code $LASTEXITCODE)" }

# 3. Tests
if (-not $NoTests) {
    & "bin\x64\$Config\Orbit.Tests\Orbit.Tests.exe"
    if ($LASTEXITCODE -ne 0) { throw "$LASTEXITCODE test(s) failed" }
}
Write-Host "Built: $PSScriptRoot\bin\x64\$Config\Orbit.App\Orbit.exe"
