#!/usr/bin/env pwsh
# Builds the c_project firmware and stages versioned copies of the app
# binary and the pages image under c_project/releases/, ready to attach to
# a GitHub Release for OTA (components/network/ota_update.c checks the
# repo's latest release for a ".bin" app and a "-pages.img" pages image).
#
# This does NOT flash anything or touch GitHub -- it only builds and
# copies a file. Creating the actual GitHub Release (and attaching the
# .bin) is a separate, deliberate step for a human to do.
$ErrorActionPreference = 'Stop'

$cProjectDir = Join-Path $PSScriptRoot 'c_project'
if (-not (Test-Path $cProjectDir)) {
    Write-Error "c_project directory not found at $cProjectDir"
    exit 1
}

# Locate and dot-source the ESP-IDF PowerShell environment (adds idf.py etc.
# to PATH for this process only).
#
# NOTE: run this script from PowerShell, not git-bash -- see
# c_project/BUILD_NOTES.md for why.
$idfProfileCandidates = @(
    'C:\Espressif\tools\Microsoft.v6.0.2.PowerShell_profile.ps1'
)
$idfProfile = $idfProfileCandidates | Where-Object { Test-Path $_ } | Select-Object -First 1
if (-not $idfProfile) {
    Write-Error "Could not find the ESP-IDF PowerShell profile script. Expected one of: $($idfProfileCandidates -join ', ')"
    exit 1
}
. $idfProfile

Push-Location $cProjectDir
try {
    # Force a CMake reconfigure before every release build. FIRMWARE_VERSION
    # (components/network/CMakeLists.txt) is computed via `git describe` at
    # CMake *configure* time, not on every build -- a plain `idf.py build`
    # after committing/tagging wouldn't notice git state changed (nothing in
    # CMakeLists.txt itself changed) and would keep baking in a stale
    # version. reconfigure is cheap (doesn't rebuild object files, just
    # reruns CMake) so it's not worth trying to detect when this is
    # actually necessary.
    Write-Output "Reconfiguring (to pick up current git describe)..."
    idf.py reconfigure
    if ($LASTEXITCODE -ne 0) {
        Write-Error "Reconfigure failed. See output above."
        exit 1
    }

    Write-Output "Building c_project..."
    idf.py build
    if ($LASTEXITCODE -ne 0) {
        Write-Error "Build failed. See output above."
        exit 1
    }

    $appBin = Join-Path $cProjectDir 'build\lightmotron.bin'
    if (-not (Test-Path $appBin)) {
        Write-Error "Build succeeded but $appBin wasn't produced."
        exit 1
    }

    # Same `git describe` invocation as components/network/CMakeLists.txt's
    # FIRMWARE_VERSION, so the filename matches what the running firmware
    # will report as its own version.
    $version = & git describe --always --tags --dirty 2>$null
    if (-not $version) { $version = 'unknown' }
    $version = $version.Trim()

    $releasesDir = Join-Path $cProjectDir 'releases'
    if (-not (Test-Path $releasesDir)) {
        New-Item -ItemType Directory -Path $releasesDir | Out-Null
    }

    $outFile = Join-Path $releasesDir "lightmotron-$version.bin"
    Copy-Item -Path $appBin -Destination $outFile -Force

    # The pages (templates + www) image. OTA writes it over the "webassets"
    # partition; the name must end in "-pages.img" (ota_update.c), and must
    # NOT end in ".bin" -- older firmware installs the first ".bin" asset
    # it finds as the app.
    $pagesBin = Join-Path $cProjectDir 'build\webassets.bin'
    if (-not (Test-Path $pagesBin)) {
        Write-Error "Build succeeded but $pagesBin wasn't produced."
        exit 1
    }
    $pagesFile = Join-Path $releasesDir "lightmotron-$version-pages.img"
    Copy-Item -Path $pagesBin -Destination $pagesFile -Force

    if ($version -match '-dirty$') {
        Write-Warning "Built from uncommitted changes ($version). Commit and tag before publishing."
    }

    Write-Output "Release files ready:"
    Write-Output "  $outFile"
    Write-Output "  $pagesFile"
    Write-Output "Firmware and pages will report their version as: $($version -replace '^[vV]', '')"
    Write-Output ""
    Write-Output "To publish for OTA, attach both files to a GitHub Release tagged"
    Write-Output "'$version' (not a draft or pre-release), e.g.:"
    Write-Output "  gh release create $version `"$outFile`" `"$pagesFile`" --title `"$version`""
}
finally {
    Pop-Location
}
