# Publish a new version of the native Orbit, so its Settings > Orbit updates can install it.
#
#   1. Raise kAppVersion in Orbit.Core\include\orbit\app_info.h (e.g. L"2.1.0"), commit and push.
#   2. Run:  powershell -ExecutionPolicy Bypass -File .\native\release.ps1
#            (optional: -Notes "- Faster scans`n- New Orbit view")
#
# It builds Release and runs the tests, signs Orbit.exe and OrbitUpdate.exe when a code-signing
# certificate is installed (says so and goes on without one), zips the app folder as
# Orbit-win-x64.zip with its .sha256 (the app checks downloads against it), tags the commit
# (v2.1.0) and pushes the tag. With the GitHub CLI ('gh') signed in it also publishes the release;
# otherwise it opens GitHub's "new release" page and the folder with both files, ready to drag in.
# The repository must be public for the app to see releases.
param([string]$Notes = "", [string]$CertThumbprint = "")

$ErrorActionPreference = "Stop"
Set-Location -Path $PSScriptRoot
$repo = "imsogene/ProDriverUpdater"
$asset = "Orbit-win-x64.zip"

$m = Select-String -Path "Orbit.Core\include\orbit\app_info.h" -Pattern 'kAppVersion = L"([0-9][0-9.]*)"' | Select-Object -First 1
if (-not $m) { throw "kAppVersion not found in app_info.h" }
$version = $m.Matches[0].Groups[1].Value
$tag = "v$version"
Write-Host "Releasing Orbit $version ($tag)" -ForegroundColor Cyan

# The release must match what is on GitHub: no uncommitted changes, everything pushed, a new tag.
if (git status --porcelain --untracked-files=no) { throw "There are uncommitted changes. Commit (and push) them first." }
git fetch --quiet origin
if ((git rev-list --count "@{u}..HEAD") -ne "0") { throw "Some commits are not pushed yet. Run 'git push' first." }
if (git ls-remote --tags origin "refs/tags/$tag") { throw "$tag already exists on GitHub. Raise kAppVersion first." }

# Build and test
& "$PSScriptRoot\build.ps1" -Config Release
$app = Join-Path $PSScriptRoot "bin\x64\Release\Orbit.App"
foreach ($f in "Orbit.exe", "OrbitUpdate.exe") { if (-not (Test-Path (Join-Path $app $f))) { throw "The build has no $f." } }

# Sign our own programs (the Windows App SDK's DLLs are signed by Microsoft already)
$cert = $null
if ($CertThumbprint) { $cert = Get-ChildItem Cert:\CurrentUser\My, Cert:\LocalMachine\My | Where-Object Thumbprint -eq $CertThumbprint | Select-Object -First 1 }
if (-not $cert) {
    $cert = Get-ChildItem Cert:\CurrentUser\My -CodeSigningCert -ErrorAction SilentlyContinue |
        Where-Object { $_.NotAfter -gt (Get-Date) -and $_.HasPrivateKey } | Sort-Object NotAfter -Descending | Select-Object -First 1
}
if ($cert) {
    $signtool = Get-ChildItem "${env:ProgramFiles(x86)}\Windows Kits\10\bin\*\x64\signtool.exe" -ErrorAction SilentlyContinue |
        Sort-Object FullName -Descending | Select-Object -First 1
    if (-not $signtool) { throw "A code-signing certificate is installed but signtool.exe wasn't found (install the Windows SDK)." }
    Write-Host "Signing with $($cert.Subject) (expires $($cert.NotAfter.ToString('d')))"
    foreach ($f in "Orbit.exe", "OrbitUpdate.exe") {
        & $signtool.FullName sign /sha1 $cert.Thumbprint /fd SHA256 /tr "http://timestamp.digicert.com" /td SHA256 /d "Orbit" (Join-Path $app $f)
        if ($LASTEXITCODE -ne 0) { throw "signtool couldn't sign $f." }
    }
} else {
    Write-Host "No code-signing certificate installed: the programs are not signed (antivirus and SmartScreen may warn)." -ForegroundColor Yellow
}

# The zip: the app folder without the debugging files
$out = Join-Path $PSScriptRoot "release\$tag"
$stage = Join-Path $out "Orbit"
if (Test-Path $out) { Remove-Item -Recurse -Force $out }
New-Item -ItemType Directory -Force -Path $stage | Out-Null
robocopy $app $stage /E /NFL /NDL /NJH /NJS /NP /XF *.pdb *.map *.lib *.exp *.ilk | Out-Null
if ($LASTEXITCODE -ge 8) { throw "Copying the app folder failed (robocopy $LASTEXITCODE)." }
$zip = Join-Path $out $asset
Compress-Archive -Path (Join-Path $stage "*") -DestinationPath $zip -CompressionLevel Optimal
$h = (Get-FileHash $zip -Algorithm SHA256).Hash.ToLower()
[System.IO.File]::WriteAllText("$zip.sha256", "$h  $asset`n")
Remove-Item -Recurse -Force $stage
Write-Host "  $asset  $([math]::Round((Get-Item $zip).Length / 1MB, 1)) MB  SHA-256 $h"

# Tag, then publish
git tag -a $tag -m "Orbit $version"
git push origin $tag
if (-not $Notes) { $Notes = "Orbit $version" }
$gh = Get-Command gh -ErrorAction SilentlyContinue
if ($gh) {
    & gh release create $tag $zip "$zip.sha256" --repo $repo --title "Orbit $version" --notes $Notes
    if ($LASTEXITCODE -ne 0) { throw "gh couldn't publish the release (the tag is pushed; publish it on GitHub)." }
    Write-Host "Published: https://github.com/$repo/releases/tag/$tag" -ForegroundColor Green
} else {
    Start-Process "https://github.com/$repo/releases/new?tag=$tag&title=Orbit%20$version"
    Start-Process $out
    Write-Host "Drag $asset and $asset.sha256 into the release page that just opened, then publish." -ForegroundColor Green
}
